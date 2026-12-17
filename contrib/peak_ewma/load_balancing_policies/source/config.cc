#include "contrib/peak_ewma/load_balancing_policies/source/config.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

Upstream::LoadBalancerPtr PeakEwmaCreator::operator()(
    Upstream::LoadBalancerParams params, OptRef<const Upstream::LoadBalancerConfig> lb_config,
    const Upstream::ClusterInfo& cluster_info, const Upstream::PrioritySet& /*priority_set*/,
    Runtime::Loader& runtime, Envoy::Random::RandomGenerator& random, TimeSource& time_source) {

  const auto* config = dynamic_cast<const TypedPeakEwmaLbConfig*>(lb_config.ptr());
  if (config == nullptr) {
    ENVOY_LOG(error, "Peak EWMA load balancer config is required");
    return nullptr;
  }

  return std::make_unique<PeakEwmaLoadBalancer>(
      params.priority_set, params.local_priority_set, cluster_info.lbStats(), runtime, random,
      PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT(cluster_info.lbConfig(),
                                                     healthy_panic_threshold, 100, 50),
      cluster_info, time_source, config->lb_config_);
}

absl::StatusOr<Upstream::LoadBalancerConfigPtr>
Factory::createTypedConfig(const Protobuf::Message& config, bool cluster_policy) {
  const auto& typed_config = dynamic_cast<const PeakEwmaLbProto&>(config);
  // Nothing checks a load balancing policy config against its proto rules, and a ring buffer of
  // zero samples would divide by zero on every recorded attempt.
  if (typed_config.has_max_samples_per_host() && typed_config.max_samples_per_host().value() == 0) {
    return absl::InvalidArgumentError("peak_ewma: max_samples_per_host must be greater than 0");
  }
  return Upstream::LoadBalancerConfigPtr{new TypedPeakEwmaLbConfig(typed_config, cluster_policy)};
}

Upstream::ThreadAwareLoadBalancerPtr
Factory::create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                const Upstream::ClusterInfo& cluster_info,
                const Upstream::PrioritySet& priority_set, Runtime::Loader& runtime,
                Envoy::Random::RandomGenerator& random, TimeSource& time_source) {
  Upstream::ThreadAwareLoadBalancerPtr thread_aware_lb =
      FactoryBase::create(lb_config, cluster_info, priority_set, runtime, random, time_source);
  // Host data must be added on the main thread before the cluster's hosts reach the workers. A
  // cluster's own policy always initializes there. Subset builds its child inside every thread's
  // load balancer, and a child cannot tell which policy built it, so no child attaches host data.
  const auto* config = dynamic_cast<const TypedPeakEwmaLbConfig*>(lb_config.ptr());
  if (config == nullptr || !config->cluster_policy_) {
    return thread_aware_lb;
  }
  return std::make_unique<PeakEwmaThreadAwareLoadBalancer>(
      std::move(thread_aware_lb), priority_set, maxSamplesPerHost(config->lb_config_), time_source);
}

/**
 * Static registration for the Factory. @see RegisterFactory.
 */
REGISTER_FACTORY(Factory, Upstream::TypedLoadBalancerFactory);

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
