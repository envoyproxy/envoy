#include "contrib/peak_ewma/load_balancing_policies/source/config.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace PeakEwma {

Upstream::LoadBalancerPtr PeakEwmaCreator::operator()(
    Upstream::LoadBalancerParams params, OptRef<const Upstream::LoadBalancerConfig> lb_config,
    const Upstream::ClusterInfo& cluster_info, const Upstream::PrioritySet& /* priority_set */,
    Runtime::Loader& runtime, Envoy::Random::RandomGenerator& random, TimeSource& time_source) {

  const auto* config = dynamic_cast<const TypedPeakEwmaLbConfig*>(lb_config.ptr());
  if (config == nullptr) {
    ENVOY_LOG(error, "Peak EWMA load balancer config is required");
    return nullptr;
  }

  // A worker load balancer reads only its own worker's priority set. The main thread priority set
  // belongs to the thread aware load balancer.
  return std::make_unique<PeakEwmaLoadBalancer>(
      params.priority_set, params.local_priority_set, cluster_info.lbStats(), runtime, random,
      PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT(cluster_info.lbConfig(),
                                                     healthy_panic_threshold, 100, 50),
      cluster_info, time_source, config->lb_config_);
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
      std::make_shared<PeakEwmaLbFactory>(lb_config, cluster_info, priority_set, runtime, random,
                                          time_source),
      priority_set, max_samples);
}

/**
 * Static registration for the Factory. @see RegisterFactory.
 */
REGISTER_FACTORY(Factory, Upstream::TypedLoadBalancerFactory);

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
