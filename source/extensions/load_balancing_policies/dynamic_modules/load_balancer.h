#pragma once

#include "envoy/common/callback.h"
#include "envoy/upstream/load_balancer.h"

#include "source/common/common/cleanup.h"
#include "source/common/common/logger.h"
#include "source/extensions/load_balancing_policies/dynamic_modules/lb_config.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace DynamicModules {

/**
 * Delivers the upstream request outcomes of its host to the dynamic module load balancer config
 * that enabled them.
 */
class DynamicModuleHostLbPolicyData : public Upstream::HostLbPolicyData {
public:
  DynamicModuleHostLbPolicyData(DynamicModuleLbConfigSharedPtr config,
                                const Upstream::HostDescription& host)
      : config_(std::move(config)), host_(host) {}

  // Upstream::HostLbPolicyData
  bool receivesOrcaLoadReport() const override { return false; }
  bool receivesUpstreamRequestOutcome() const override { return true; }
  void onUpstreamRequestOutcome(const Upstream::UpstreamRequestOutcome& outcome) override;

private:
  const DynamicModuleLbConfigSharedPtr config_;
  // The host owns this data, so the host outlives it.
  const Upstream::HostDescription& host_;
};

/**
 * A load balancer implementation that delegates host selection to a dynamic module.
 */
class DynamicModuleLoadBalancer : public Upstream::LoadBalancer,
                                  public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  DynamicModuleLoadBalancer(DynamicModuleLbConfigSharedPtr config,
                            const Upstream::PrioritySet& priority_set,
                            const std::string& cluster_name);
  ~DynamicModuleLoadBalancer() override;

  // Upstream::LoadBalancer
  Upstream::HostSelectionResponse chooseHost(Upstream::LoadBalancerContext* context) override;
  Upstream::HostConstSharedPtr peekAnotherHost(Upstream::LoadBalancerContext* context) override;
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetimeCallbacks() override;
  std::optional<Upstream::SelectedPoolAndConnection>
  selectExistingConnection(Upstream::LoadBalancerContext* context, const Upstream::Host& host,
                           std::vector<uint8_t>& hash_key) override;

  // Accessors for callbacks.
  const std::string& clusterName() const { return cluster_name_; }
  const Upstream::PrioritySet& prioritySet() const { return priority_set_; }

  // Per-host custom data storage.
  bool setHostData(uint32_t priority, size_t index, uintptr_t data);
  bool getHostData(uint32_t priority, size_t index, uintptr_t* data) const;

  // Accessors for hosts added/removed during the on_host_membership_update callback.
  const Upstream::HostVector* hostsAdded() const { return hosts_added_; }
  const Upstream::HostVector* hostsRemoved() const { return hosts_removed_; }

  [[nodiscard]] Cleanup setInCallbackForTest() {
    in_callback_ = true;
    return Cleanup([this]() { in_callback_ = false; });
  }

private:
  DynamicModuleLbConfigSharedPtr config_;
  const Upstream::PrioritySet& priority_set_;
  std::string cluster_name_;
  envoy_dynamic_module_type_lb_module_ptr in_module_lb_{nullptr};

  // Handle for the member update callback registration. Automatically unregisters on destruction.
  Envoy::Common::CallbackHandlePtr member_update_cb_;

  // Temporary pointers to host vectors, valid only during on_host_membership_update callback.
  const Upstream::HostVector* hosts_added_{};
  const Upstream::HostVector* hosts_removed_{};

  // Guard against re-entrant calls into choose_host or membership update.
  bool in_callback_{false};

  // Per-host data storage keyed by the host, so a value stays with its host when a membership
  // update moves the host to another index. The member update callback drops the values of removed
  // hosts, so a host allocated later at the same memory address starts with none. This is
  // per-LB-instance (per-worker).
  absl::flat_hash_map<const Upstream::Host*, uintptr_t> per_host_data_;
};

} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
