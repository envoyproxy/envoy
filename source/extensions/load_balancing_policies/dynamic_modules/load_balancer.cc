#include "source/extensions/load_balancing_policies/dynamic_modules/load_balancer.h"

#include "source/common/common/cleanup.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace DynamicModules {

void DynamicModuleHostLbPolicyData::onUpstreamRequestOutcome(
    const Upstream::UpstreamRequestOutcome& outcome) {
  // A logical DNS host replaces its address on re-resolution, so hold it for the call.
  const Network::Address::InstanceConstSharedPtr address = host_.address();
  const absl::string_view address_str = address->asStringView();
  config_->on_upstream_request_outcome_(config_.get(), config_->in_module_config_,
                                        {address_str.data(), address_str.size()},
                                        static_cast<uint32_t>(outcome.response_code.value_or(0)),
                                        static_cast<uint64_t>(outcome.latency.count()));
}

DynamicModuleLoadBalancer::DynamicModuleLoadBalancer(DynamicModuleLbConfigSharedPtr config,
                                                     const Upstream::PrioritySet& priority_set,
                                                     const std::string& cluster_name)
    : config_(std::move(config)), priority_set_(priority_set), cluster_name_(cluster_name) {
  // Create the in-module load balancer instance.
  in_module_lb_ = config_->on_lb_new_(config_->in_module_config_, this);
  if (in_module_lb_ == nullptr) {
    ENVOY_LOG(error, "failed to create in-module load balancer instance");
    return;
  }

  // Register for host membership updates.
  member_update_cb_ = priority_set_.addMemberUpdateCb(
      [this](const Upstream::HostVector& hosts_added, const Upstream::HostVector& hosts_removed) {
        // Drop the values of the removed hosts.
        for (const auto& host : hosts_removed) {
          per_host_data_.erase(host.get());
        }
        hosts_added_ = &hosts_added;
        hosts_removed_ = &hosts_removed;
        in_callback_ = true;
        Cleanup cleanup([this]() {
          in_callback_ = false;
          hosts_added_ = nullptr;
          hosts_removed_ = nullptr;
        });
        config_->on_host_membership_update_(this, in_module_lb_, hosts_added.size(),
                                            hosts_removed.size());
      });
}

DynamicModuleLoadBalancer::~DynamicModuleLoadBalancer() {
  if (in_module_lb_ != nullptr && config_->on_lb_destroy_ != nullptr) {
    config_->on_lb_destroy_(in_module_lb_);
    in_module_lb_ = nullptr;
  }
}

Upstream::HostSelectionResponse
DynamicModuleLoadBalancer::chooseHost(Upstream::LoadBalancerContext* context) {
  if (in_module_lb_ == nullptr || in_callback_) {
    return {nullptr};
  }

  in_callback_ = true;
  Cleanup cleanup([this]() { in_callback_ = false; });
  // Call the module's chooseHost function.
  uint32_t priority = 0;
  uint32_t host_index = 0;
  bool selected = config_->on_choose_host_(this, in_module_lb_, context, &priority, &host_index);

  if (!selected) {
    return {nullptr};
  }

  const auto& host_sets = priority_set_.hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    ENVOY_LOG(warn, "dynamic module returned invalid priority {} (priorities: {})", priority,
              host_sets.size());
    return {nullptr};
  }

  const auto& healthy_hosts = host_sets[priority]->healthyHosts();
  if (host_index >= healthy_hosts.size()) {
    ENVOY_LOG(warn,
              "dynamic module returned invalid host index {} at priority {} (healthy hosts: {})",
              host_index, priority, healthy_hosts.size());
    return {nullptr};
  }

  return {healthy_hosts[host_index]};
}

Upstream::HostConstSharedPtr
DynamicModuleLoadBalancer::peekAnotherHost(Upstream::LoadBalancerContext*) {
  // Not implemented - return nullptr.
  return nullptr;
}

OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks>
DynamicModuleLoadBalancer::lifetimeCallbacks() {
  return {};
}

std::optional<Upstream::SelectedPoolAndConnection>
DynamicModuleLoadBalancer::selectExistingConnection(Upstream::LoadBalancerContext*,
                                                    const Upstream::Host&, std::vector<uint8_t>&) {
  return std::nullopt;
}

bool DynamicModuleLoadBalancer::setHostData(uint32_t priority, size_t index, uintptr_t data) {
  const auto& host_sets = priority_set_.hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return false;
  }
  const Upstream::Host* host = hosts[index].get();
  if (data == 0) {
    per_host_data_.erase(host);
  } else {
    per_host_data_[host] = data;
  }
  return true;
}

bool DynamicModuleLoadBalancer::getHostData(uint32_t priority, size_t index,
                                            uintptr_t* data) const {
  const auto& host_sets = priority_set_.hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return false;
  }
  auto it = per_host_data_.find(hosts[index].get());
  if (it != per_host_data_.end()) {
    *data = it->second;
  } else {
    *data = 0;
  }
  return true;
}

} // namespace DynamicModules
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
