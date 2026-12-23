#pragma once

#include "envoy/server/factory_context.h"
#include "envoy/upstream/load_balancer.h"

#include "source/common/common/logger.h"
#include "source/common/upstream/load_balancer_factory_base.h"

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
  explicit TypedPeakEwmaLbConfig(const PeakEwmaLbProto& lb_config) : lb_config_(lb_config) {}

  PeakEwmaLbProto lb_config_;
};

struct PeakEwmaCreator : public Logger::Loggable<Logger::Id::upstream> {
  Upstream::LoadBalancerPtr operator()(
      Upstream::LoadBalancerParams params, OptRef<const Upstream::LoadBalancerConfig> lb_config,
      const Upstream::ClusterInfo& cluster_info, const Upstream::PrioritySet& priority_set,
      Runtime::Loader& runtime, Envoy::Random::RandomGenerator& random, TimeSource& time_source);
};

/**
 * Builds one worker load balancer per worker on that worker's own priority set. It holds only
 * state shared read-only with the workers and never refers back to the thread aware load balancer.
 */
class PeakEwmaLbFactory : public Upstream::LoadBalancerFactory {
public:
  PeakEwmaLbFactory(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                    const Upstream::ClusterInfo& cluster_info,
                    const Upstream::PrioritySet& priority_set, Runtime::Loader& runtime,
                    Envoy::Random::RandomGenerator& random, TimeSource& time_source)
      : lb_config_(lb_config), cluster_info_(cluster_info), priority_set_(priority_set),
        runtime_(runtime), random_(random), time_source_(time_source) {}

  Upstream::LoadBalancerPtr create(Upstream::LoadBalancerParams params) override {
    return PeakEwmaCreator()(params, lb_config_, cluster_info_, priority_set_, runtime_, random_,
                             time_source_);
  }

  bool recreateOnHostChangeDeprecated() const override { return false; }

private:
  OptRef<const Upstream::LoadBalancerConfig> lb_config_;
  const Upstream::ClusterInfo& cluster_info_;
  const Upstream::PrioritySet& priority_set_;
  Runtime::Loader& runtime_;
  Envoy::Random::RandomGenerator& random_;
  TimeSource& time_source_;
};

/**
 * The main thread half of the policy. initialize() attaches the per-host RTT data to the hosts of
 * the main thread priority set, and to each host a later update adds, before any worker reads it.
 */
class PeakEwmaThreadAwareLoadBalancer : public Upstream::ThreadAwareLoadBalancer {
public:
  PeakEwmaThreadAwareLoadBalancer(Upstream::LoadBalancerFactorySharedPtr factory,
                                  const Upstream::PrioritySet& priority_set, size_t max_samples)
      : factory_(std::move(factory)), host_data_attacher_(priority_set, max_samples) {}

  Upstream::LoadBalancerFactorySharedPtr factory() override { return factory_; }
  absl::Status initialize() override {
    host_data_attacher_.initialize();
    return absl::OkStatus();
  }

private:
  Upstream::LoadBalancerFactorySharedPtr factory_;
  PeakEwmaHostDataAttacher host_data_attacher_;
};

class Factory : public Upstream::TypedLoadBalancerFactoryBase<PeakEwmaLbProto> {
public:
  Factory() : TypedLoadBalancerFactoryBase("envoy.load_balancing_policies.peak_ewma") {}

  Upstream::ThreadAwareLoadBalancerPtr create(OptRef<const Upstream::LoadBalancerConfig> lb_config,
                                              const Upstream::ClusterInfo& cluster_info,
                                              const Upstream::PrioritySet& priority_set,
                                              Runtime::Loader& runtime,
                                              Envoy::Random::RandomGenerator& random,
                                              TimeSource& time_source) override;

  absl::StatusOr<Upstream::LoadBalancerConfigPtr>
  loadConfig(Server::Configuration::ServerFactoryContext&,
             const Protobuf::Message& config) override {
    const auto& typed_config = dynamic_cast<const PeakEwmaLbProto&>(config);
    return Upstream::LoadBalancerConfigPtr{new TypedPeakEwmaLbConfig(typed_config)};
  }
};

DECLARE_FACTORY(Factory);

} // namespace PeakEwma
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
