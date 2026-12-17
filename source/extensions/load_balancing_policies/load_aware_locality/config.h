#pragma once

#include "envoy/extensions/load_balancing_policies/load_aware_locality/v3/load_aware_locality.pb.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/upstream_factory_context.h"
#include "envoy/upstream/load_balancer.h"

#include "source/extensions/load_balancing_policies/common/factory_base.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace LoadAwareLocality {

using LoadAwareLocalityLbProto =
    envoy::extensions::load_balancing_policies::load_aware_locality::v3::LoadAwareLocality;

class Factory : public Upstream::TypedLoadBalancerFactoryBase<LoadAwareLocalityLbProto> {
public:
  Factory()
      : Upstream::TypedLoadBalancerFactoryBase<LoadAwareLocalityLbProto>(
            "envoy.load_balancing_policies.load_aware_locality") {}

  Upstream::ThreadAwareLoadBalancerPtr create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                                              const Upstream::ClusterInfo& cluster_info,
                                              const Upstream::PrioritySet& priority_set,
                                              Runtime::Loader& runtime,
                                              Envoy::Random::RandomGenerator& random,
                                              TimeSource& time_source) override;

  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  loadConfig(Server::Configuration::ServerFactoryContext& context,
             const Protobuf::Message& config) override;

  // Loads the child through createLoadBalancerConfig so a child that registers an init target
  // (e.g. a dynamic module) holds cluster warming as it would at top level.
  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createLoadBalancerConfig(Server::Configuration::UpstreamFactoryContext& context,
                           const Protobuf::Message& config) override;

private:
  // The child is loaded through createLoadBalancerConfig when upstream_context is set, otherwise
  // through loadConfig.
  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createConfigInternal(Server::Configuration::ServerFactoryContext& context,
                       OptRef<Server::Configuration::UpstreamFactoryContext> upstream_context,
                       const Protobuf::Message& config);
};

DECLARE_FACTORY(Factory);

} // namespace LoadAwareLocality
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
