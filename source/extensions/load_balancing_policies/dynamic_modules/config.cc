#include "source/extensions/load_balancing_policies/dynamic_modules/config.h"

#include "envoy/server/factory_context.h"

#include "source/common/common/assert.h"
#include "source/common/common/thread.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/load_balancing_policies/dynamic_modules/load_balancer.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace DynamicModules {

namespace {

/**
 * Thread-aware load balancer implementation that creates DynamicModuleLoadBalancer instances.
 */
class ThreadAwareLb : public Upstream::ThreadAwareLoadBalancer {
public:
  ThreadAwareLb(Upstream::LoadBalancerFactorySharedPtr factory,
                DynamicModuleLbConfigSharedPtr config, const Upstream::PrioritySet& priority_set,
                bool attach_host_lb_policy_data)
      : factory_(std::move(factory)), config_(std::move(config)), priority_set_(priority_set),
        attach_host_lb_policy_data_(attach_host_lb_policy_data) {}

  Upstream::LoadBalancerFactorySharedPtr factory() override { return factory_; }
  absl::Status initialize() override {
    if (!attach_host_lb_policy_data_) {
      return absl::OkStatus();
    }
    // The hosts are shared with the workers, so their data is added only on the main thread, which
    // keeps a composite that built this policy per worker from adding it under a running worker.
    if (!Thread::MainThread::isMainOrTestThread()) {
      IS_ENVOY_BUG("dynamic module load balancer host data must be attached on the main thread");
      return absl::OkStatus();
    }
    for (const auto& host_set : priority_set_.hostSetsPerPriority()) {
      addHostLbPolicyData(host_set->hosts());
    }
    priority_update_cb_ = priority_set_.addPriorityUpdateCb(
        [this](uint32_t, const Upstream::HostVector& hosts_added, const Upstream::HostVector&) {
          addHostLbPolicyData(hosts_added);
        });
    return absl::OkStatus();
  }

private:
  void addHostLbPolicyData(const Upstream::HostVector& hosts) {
    for (const auto& host : hosts) {
      if (!host->typedLbPolicyData<DynamicModuleHostLbPolicyData>().has_value()) {
        host->addLbPolicyData(std::make_unique<DynamicModuleHostLbPolicyData>(config_, *host));
      }
    }
  }

  Upstream::LoadBalancerFactorySharedPtr factory_;
  const DynamicModuleLbConfigSharedPtr config_;
  const Upstream::PrioritySet& priority_set_;
  const bool attach_host_lb_policy_data_;
  Envoy::Common::CallbackHandlePtr priority_update_cb_;
};

/**
 * Factory for creating worker-local DynamicModuleLoadBalancer instances.
 */
class LbFactory : public Upstream::LoadBalancerFactory {
public:
  LbFactory(DynamicModuleLbConfigSharedPtr config, const std::string& cluster_name)
      : config_(std::move(config)), cluster_name_(cluster_name) {}

  Upstream::LoadBalancerPtr create(Upstream::LoadBalancerParams params) override {
    return std::make_unique<DynamicModuleLoadBalancer>(config_, params.priority_set, cluster_name_);
  }

  bool recreateOnHostChangeDeprecated() const override { return false; }

private:
  DynamicModuleLbConfigSharedPtr config_;
  const std::string cluster_name_;
};

} // namespace

Upstream::ThreadAwareLoadBalancerPtr
Factory::create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                const Upstream::ClusterInfo& cluster_info,
                const Upstream::PrioritySet& priority_set, Runtime::Loader&,
                Random::RandomGenerator& /*random*/, TimeSource& /*time_source*/) {
  const auto* typed_config = dynamic_cast<const TypedDynamicModuleLbConfig*>(lb_config.ptr());
  ASSERT(typed_config != nullptr, "Invalid dynamic module load balancer config");

  // Host data must be added on the main thread before the cluster's hosts reach the workers. A
  // cluster's own policy always initializes there, while subset builds its child inside every
  // thread's load balancer, so only a cluster's own policy can enable the results.
  const bool attach_host_lb_policy_data = typed_config->config()->receivesUpstreamRequestResults();
  return std::make_unique<ThreadAwareLb>(
      std::make_shared<LbFactory>(typed_config->config(), cluster_info.name()),
      typed_config->config(), priority_set, attach_host_lb_policy_data);
}

absl::StatusOr<Upstream::LoadBalancerConfigPtr>
Factory::createConfigInternal(Server::Configuration::ServerFactoryContext& context,
                              Init::Manager& init_manager, const Protobuf::Message& config,
                              bool cluster_policy) {
  const auto& typed_config = dynamic_cast<const DynamicModulesLbProto&>(config);
  const auto& module_config = typed_config.dynamic_module_config();

  // Load balancing policies do not support remote module sources, so no init manager or async
  // callback is passed; only the synchronous local-file and by-name paths can succeed here.
  auto load_result = Envoy::Extensions::DynamicModules::newDynamicModuleByConfig(
      module_config, typed_config.lb_policy_name(), context);
  RETURN_IF_NOT_OK_REF(load_result.status());
  auto dynamic_module = std::move(load_result->loaded);

  // Use configured metrics namespace or fall back to the default.
  const std::string metrics_namespace = module_config.metrics_namespace().empty()
                                            ? std::string(DefaultMetricsNamespace)
                                            : module_config.metrics_namespace();

  // Create the load balancer configuration.
  std::string config_bytes;
  if (typed_config.has_lb_policy_config()) {
    auto config_or_error = MessageUtil::knownAnyToBytes(typed_config.lb_policy_config());
    if (!config_or_error.ok()) {
      Envoy::Extensions::DynamicModules::incrementLoadFailure(
          context, typed_config.lb_policy_name(),
          Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
      return config_or_error.status();
    }
    config_bytes = std::move(config_or_error.value());
  }
  const auto fail = [&](absl::string_view message) -> absl::Status {
    Envoy::Extensions::DynamicModules::incrementLoadFailure(
        context, typed_config.lb_policy_name(),
        Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
    return absl::InvalidArgumentError(
        fmt::format("failed to create load balancer config for module '{}': {}",
                    module_config.name(), message));
  };

  auto lb_config_or_error =
      DynamicModuleLbConfig::create(typed_config.lb_policy_name(), config_bytes, metrics_namespace,
                                    std::move(dynamic_module), context.serverScope());
  if (!lb_config_or_error.ok()) {
    return fail(lb_config_or_error.status().message());
  }

  // When the runtime guard is enabled, register the metrics namespace as a custom stat namespace.
  // This causes the namespace prefix to be stripped from prometheus output and no envoy_ prefix
  // is added. This is the legacy behavior for backward compatibility.
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.dynamic_modules_strip_custom_stat_prefix")) {
    context.api().customStatNamespaces().registerStatNamespace(metrics_namespace);
  }

  auto typed_lb_config_or_error = TypedDynamicModuleLbConfig::create(
      std::move(lb_config_or_error.value()), context, init_manager, cluster_policy);
  if (!typed_lb_config_or_error.ok()) {
    return fail(typed_lb_config_or_error.status().message());
  }
  return std::move(typed_lb_config_or_error.value());
}

REGISTER_FACTORY(Factory, Upstream::TypedLoadBalancerFactory);

} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
