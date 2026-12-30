#include "contrib/peak_ewma/load_balancing_policies/source/config.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

Upstream::LoadBalancerPtr PeakEwmaLbFactory::create(Upstream::LoadBalancerParams params) {
  const auto* config = dynamic_cast<const TypedPeakEwmaLbConfig*>(lb_config_.ptr());
  if (config == nullptr) {
    ENVOY_LOG(error, "Peak EWMA load balancer config is required");
    return nullptr;
  }

  // A worker load balancer reads only the priority set it is built on. The main thread priority set
  // belongs to the thread aware load balancer.
  return std::make_unique<PeakEwmaLoadBalancer>(
      params.priority_set, params.local_priority_set, cluster_info_.lbStats(), runtime_, random_,
      PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT(cluster_info_.lbConfig(),
                                                     healthy_panic_threshold, 100, 50),
      cluster_info_, time_source_, config->lb_config_);
}

absl::StatusOr<Upstream::LoadBalancerConfigPtr>
Factory::loadConfig(Server::Configuration::ServerFactoryContext&, const Protobuf::Message& config) {
  const auto& typed_config = dynamic_cast<const PeakEwmaLbProto&>(config);
  // The cluster does not check a load balancing policy config against its proto rules, so the
  // lower bound of the RTT ring of each host is checked here.
  if (typed_config.has_max_samples_per_host() && typed_config.max_samples_per_host().value() == 0) {
    return absl::InvalidArgumentError("peak_ewma: max_samples_per_host must be greater than 0");
  }
  return Upstream::LoadBalancerConfigPtr{new TypedPeakEwmaLbConfig(typed_config)};
}

Upstream::ThreadAwareLoadBalancerPtr
Factory::create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                const Upstream::ClusterInfo& cluster_info,
                const Upstream::PrioritySet& priority_set, Runtime::Loader& runtime,
                Envoy::Random::RandomGenerator& random, TimeSource& time_source) {
  const auto* config = dynamic_cast<const TypedPeakEwmaLbConfig*>(lb_config.ptr());
  const PeakEwmaLbProto default_config;
  const size_t max_samples =
      maxSamplesPerHost(config != nullptr ? config->lb_config_ : default_config);
  return std::make_unique<PeakEwmaThreadAwareLoadBalancer>(
      std::make_shared<PeakEwmaLbFactory>(lb_config, cluster_info, runtime, random, time_source),
      priority_set, max_samples, time_source);
}

/**
 * Static registration for the Factory. @see RegisterFactory.
 */
REGISTER_FACTORY(Factory, Upstream::TypedLoadBalancerFactory);

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
