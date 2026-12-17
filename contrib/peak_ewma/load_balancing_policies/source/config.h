#pragma once

#include "envoy/upstream/load_balancer.h"

#include "source/common/common/logger.h"
#include "source/extensions/load_balancing_policies/common/factory_base.h"

#include "contrib/envoy/extensions/load_balancing_policies/peak_ewma/v3alpha/peak_ewma.pb.h"
#include "contrib/envoy/extensions/load_balancing_policies/peak_ewma/v3alpha/peak_ewma.pb.validate.h"
#include "contrib/peak_ewma/load_balancing_policies/source/peak_ewma_lb.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

using PeakEwmaLbProto = envoy::extensions::load_balancing_policies::peak_ewma::v3alpha::PeakEwma;

class TypedPeakEwmaLbConfig : public Upstream::LoadBalancerConfig {
public:
  explicit TypedPeakEwmaLbConfig(const PeakEwmaLbProto& lb_config, bool cluster_policy = false)
      : lb_config_(lb_config), cluster_policy_(cluster_policy) {}

  PeakEwmaLbProto lb_config_;
  // True when this is the cluster's own load balancing policy, not the child of another policy.
  const bool cluster_policy_;
};

struct PeakEwmaCreator : public Logger::Loggable<Logger::Id::upstream> {
  Upstream::LoadBalancerPtr operator()(
      Upstream::LoadBalancerParams params, OptRef<const Upstream::LoadBalancerConfig> lb_config,
      const Upstream::ClusterInfo& cluster_info, const Upstream::PrioritySet& priority_set,
      Runtime::Loader& runtime, Envoy::Random::RandomGenerator& random, TimeSource& time_source);
};

class Factory
    : public ::Envoy::Extensions::LoadBalancingPolicies::Common::FactoryBase<PeakEwmaLbProto,
                                                                             PeakEwmaCreator> {
public:
  Factory() : FactoryBase("envoy.load_balancing_policies.peak_ewma") {}

  Upstream::ThreadAwareLoadBalancerPtr create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                                              const Upstream::ClusterInfo& cluster_info,
                                              const Upstream::PrioritySet& priority_set,
                                              Runtime::Loader& runtime,
                                              Envoy::Random::RandomGenerator& random,
                                              TimeSource& time_source) override;

  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  loadConfig(Server::Configuration::ServerFactoryContext&,
             const Protobuf::Message& config) override {
    return createTypedConfig(config, /*cluster_policy=*/false);
  }

  // A cluster creates its own policy through createLoadBalancerConfig, while a composite policy
  // such as subset loads its child through loadConfig.
  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createLoadBalancerConfig(Server::Configuration::UpstreamFactoryContext&,
                           const Protobuf::Message& config) override {
    return createTypedConfig(config, /*cluster_policy=*/true);
  }

private:
  static absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  createTypedConfig(const Protobuf::Message& config, bool cluster_policy);
};

DECLARE_FACTORY(Factory);

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
