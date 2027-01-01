#pragma once

#include "envoy/extensions/load_balancing_policies/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/extensions/load_balancing_policies/dynamic_modules/v3/dynamic_modules.pb.validate.h"
#include "envoy/upstream/load_balancer.h"

#include "source/common/common/logger.h"
#include "source/common/upstream/load_balancer_factory_base.h"
#include "source/extensions/load_balancing_policies/dynamic_modules/lb_config.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace DynamicModules {

using DynamicModulesLbProto = envoy::extensions::load_balancing_policies::dynamic_modules::v3::
    DynamicModulesLoadBalancerConfig;

/**
 * Factory for creating Dynamic Module load balancers.
 */
class Factory : public Upstream::TypedLoadBalancerFactoryBase<DynamicModulesLbProto>,
                public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  Factory() : TypedLoadBalancerFactoryBase("envoy.load_balancing_policies.dynamic_modules") {}

  Upstream::ThreadAwareLoadBalancerPtr create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                                              const Upstream::ClusterInfo& cluster_info,
                                              const Upstream::PrioritySet& priority_set,
                                              Runtime::Loader& runtime,
                                              Random::RandomGenerator& random,
                                              TimeSource& time_source) override;

  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  loadConfig(Server::Configuration::ServerFactoryContext& context,
             const Protobuf::Message& config) override {
    return createConfigInternal(context, context.initManager(), config, /*cluster_policy=*/false);
  }

  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createLoadBalancerConfig(Server::Configuration::UpstreamFactoryContext& context,
                           const Protobuf::Message& config) override {
    return createConfigInternal(context.serverFactoryContext(), context.initManager(), config,
                                /*cluster_policy=*/true);
  }

private:
  // A cluster creates its own policy through createLoadBalancerConfig, while a composite policy
  // such as subset loads its child through loadConfig.
  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createConfigInternal(Server::Configuration::ServerFactoryContext& context,
                       Init::Manager& init_manager, const Protobuf::Message& config,
                       bool cluster_policy);
};

DECLARE_FACTORY(Factory);

} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
