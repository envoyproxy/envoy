// NOLINT(namespace-envoy)

// This file provides host-side implementations for the cluster dynamic module ABI callbacks.

#include <chrono>
#include <cstring>
#include <deque>
#include <string>

#include "envoy/registry/registry.h"

#include "source/common/common/assert.h"
#include "source/common/common/safe_memcpy.h"
#include "source/common/common/thread.h"
#include "source/common/http/message_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/clusters/dynamic_modules/cluster.h"
#include "source/extensions/clusters/dynamic_modules/persistent_host_set.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"

using Envoy::Extensions::Clusters::DynamicModules::PersistentHostSet;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::isValidModuleBuffer;
using Envoy::Extensions::DynamicModules::MetricRegistry;

namespace {

Envoy::Extensions::Clusters::DynamicModules::DynamicModuleCluster*
getCluster(envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr) {
  return static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleCluster*>(
      cluster_envoy_ptr);
}

Envoy::Extensions::Clusters::DynamicModules::DynamicModuleLoadBalancer*
getLb(envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr) {
  return static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleLoadBalancer*>(
      lb_envoy_ptr);
}

Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterConfig*
getConfig(envoy_dynamic_module_type_cluster_config_envoy_ptr config_envoy_ptr) {
  return static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterConfig*>(
      config_envoy_ptr);
}

Envoy::Upstream::LoadBalancerContext*
getContext(envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr) {
  return static_cast<Envoy::Upstream::LoadBalancerContext*>(context_envoy_ptr);
}

// Helper that maps a host_stat enum to its counter/gauge accessor on HostStats.
uint64_t readHostStat(const Envoy::Upstream::HostStats& host_stats,
                      envoy_dynamic_module_type_host_stat stat) {
  switch (stat) {
  case envoy_dynamic_module_type_host_stat_CxConnectFail:
    return host_stats.cx_connect_fail_.value();
  case envoy_dynamic_module_type_host_stat_CxTotal:
    return host_stats.cx_total_.value();
  case envoy_dynamic_module_type_host_stat_RqError:
    return host_stats.rqError().value();
  case envoy_dynamic_module_type_host_stat_RqSuccess:
    return host_stats.rqSuccess().value();
  case envoy_dynamic_module_type_host_stat_RqTimeout:
    return host_stats.rq_timeout_.value();
  case envoy_dynamic_module_type_host_stat_RqTotal:
    return host_stats.rqTotal().value();
  case envoy_dynamic_module_type_host_stat_CxActive:
    return host_stats.cx_active_.value();
  case envoy_dynamic_module_type_host_stat_RqActive:
    return host_stats.rq_active_.value();
  }
  return 0;
}

// Helper to look up a metadata value by filter name and key for a host in the cluster priority set.
const Envoy::Protobuf::Value*
getClusterHostMetadataValue(envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
                            uint32_t priority, size_t index,
                            envoy_dynamic_module_type_module_buffer filter_name,
                            envoy_dynamic_module_type_module_buffer key) {
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return nullptr;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return nullptr;
  }
  const auto& metadata = hosts[index]->metadata();
  if (metadata == nullptr) {
    return nullptr;
  }
  const auto& filter_metadata = metadata->filter_metadata();
  absl::string_view filter_name_view(filter_name.ptr, filter_name.length);
  auto filter_it = filter_metadata.find(filter_name_view);
  if (filter_it == filter_metadata.end()) {
    return nullptr;
  }
  absl::string_view key_view(key.ptr, key.length);
  auto field_it = filter_it->second.fields().find(key_view);
  if (field_it == filter_it->second.fields().end()) {
    return nullptr;
  }
  return &field_it->second;
}

// Builds the tag vector using a caller-owned stack-local pool so the registry's shared stat name
// pool is not mutated from worker threads. Returned tags borrow storage from `dynamic_pool`.
Envoy::Stats::StatNameTagVector buildTagsForClusterMetric(
    Envoy::Stats::StatNameDynamicPool& dynamic_pool, const Envoy::Stats::StatNameVec& label_names,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length) {
  ASSERT(label_values_length == label_names.size());
  Envoy::Stats::StatNameTagVector tags;
  tags.reserve(label_values_length);
  for (size_t i = 0; i < label_values_length; i++) {
    absl::string_view label_value_view(label_values[i].ptr, label_values[i].length);
    auto label_value = dynamic_pool.add(label_value_view);
    tags.push_back(Envoy::Stats::StatNameTag(label_names[i], label_value));
  }
  return tags;
}

// Shared preamble for the three resolve callbacks. Validates the id and the label count, then hands
// the built tag vector to `resolver`. The dynamic pool is stack local, so it releases the
// label-value storage on return, which is fine because `resolver` only needs it to look the child
// metric up.
template <typename VecHandleGetter, typename Resolver>
envoy_dynamic_module_type_metrics_result
resolveClusterMetric(envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr,
                     size_t id, envoy_dynamic_module_type_module_buffer* label_values,
                     size_t label_values_length, VecHandleGetter get_vec, Resolver resolver) {
  auto* config = getConfig(cluster_config_envoy_ptr);
  auto vec = get_vec(*config, id);
  if (!vec.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != vec->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags =
      buildTagsForClusterMetric(dynamic_pool, vec->labelNames(), label_values, label_values_length);
  resolver(*vec, config->metrics().scope(), tags);
  return envoy_dynamic_module_type_metrics_result_Success;
}

bool addHosts(envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr, uint32_t priority,
              const envoy_dynamic_module_type_module_buffer* addresses,
              const envoy_dynamic_module_type_module_buffer* hostnames, const uint32_t* weights,
              const envoy_dynamic_module_type_module_buffer* regions,
              const envoy_dynamic_module_type_module_buffer* zones,
              const envoy_dynamic_module_type_module_buffer* sub_zones,
              const envoy_dynamic_module_type_module_buffer* metadata_pairs,
              size_t metadata_pairs_per_host, size_t count,
              envoy_dynamic_module_type_cluster_host_envoy_ptr* result_host_ptrs) {
  auto* cluster = getCluster(cluster_envoy_ptr);
  std::vector<std::string> address_strings;
  address_strings.reserve(count);
  std::vector<absl::string_view> hostname_views;
  if (hostnames != nullptr) {
    hostname_views.reserve(count);
  }
  std::vector<uint32_t> weight_vec(weights, weights + count);
  std::vector<std::string> region_strings;
  region_strings.reserve(count);
  std::vector<std::string> zone_strings;
  zone_strings.reserve(count);
  std::vector<std::string> sub_zone_strings;
  sub_zone_strings.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    address_strings.emplace_back(addresses[i].ptr, addresses[i].length);
    if (hostnames != nullptr) {
      hostname_views.emplace_back(hostnames[i].length == 0
                                      ? absl::string_view()
                                      : absl::string_view(hostnames[i].ptr, hostnames[i].length));
    }
    region_strings.emplace_back(regions[i].ptr, regions[i].length);
    zone_strings.emplace_back(zones[i].ptr, zones[i].length);
    sub_zone_strings.emplace_back(sub_zones[i].ptr, sub_zones[i].length);
  }

  // Parse metadata triples: each host has metadata_pairs_per_host triples of
  // (filter_name, key, value), laid out contiguously.
  std::vector<std::vector<std::tuple<std::string, std::string, std::string>>> metadata_vec;
  if (metadata_pairs != nullptr && metadata_pairs_per_host > 0) {
    metadata_vec.resize(count);
    for (size_t i = 0; i < count; ++i) {
      metadata_vec[i].reserve(metadata_pairs_per_host);
      for (size_t j = 0; j < metadata_pairs_per_host; ++j) {
        size_t base = (i * metadata_pairs_per_host + j) * 3;
        std::string filter_name(metadata_pairs[base].ptr, metadata_pairs[base].length);
        std::string key(metadata_pairs[base + 1].ptr, metadata_pairs[base + 1].length);
        std::string value(metadata_pairs[base + 2].ptr, metadata_pairs[base + 2].length);
        metadata_vec[i].emplace_back(std::move(filter_name), std::move(key), std::move(value));
      }
    }
  }

  std::vector<Envoy::Upstream::HostSharedPtr> result_hosts;
  if (!cluster->addHosts(address_strings, hostname_views, weight_vec, region_strings, zone_strings,
                         sub_zone_strings, metadata_vec, result_hosts, priority)) {
    return false;
  }
  for (size_t i = 0; i < result_hosts.size(); ++i) {
    result_host_ptrs[i] = const_cast<Envoy::Upstream::Host*>(result_hosts[i].get());
  }
  return true;
}

// Host selection runs serially per worker thread, so a thread local deque gives each serialized
// filter state value a stable address for the duration of the host selection callback. A deque is
// used because it never relocates existing elements. The depth counter clears the storage when the
// outermost callback is entered and again when it returns.
thread_local std::deque<std::string> cluster_lb_filter_state_scratch;
thread_local uint32_t cluster_lb_hook_depth = 0;

} // namespace

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicModules {
ClusterLbFilterStateScratchGuard::ClusterLbFilterStateScratchGuard() {
  if (++cluster_lb_hook_depth == 1) {
    cluster_lb_filter_state_scratch.clear();
  }
}
ClusterLbFilterStateScratchGuard::~ClusterLbFilterStateScratchGuard() {
  if (--cluster_lb_hook_depth == 0) {
    cluster_lb_filter_state_scratch.clear();
  }
}
size_t clusterLbFilterStateScratchSizeForTest() { return cluster_lb_filter_state_scratch.size(); }
} // namespace DynamicModules
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy

extern "C" {

bool envoy_dynamic_module_callback_cluster_add_hosts(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr, uint32_t priority,
    const envoy_dynamic_module_type_module_buffer* addresses, const uint32_t* weights,
    const envoy_dynamic_module_type_module_buffer* regions,
    const envoy_dynamic_module_type_module_buffer* zones,
    const envoy_dynamic_module_type_module_buffer* sub_zones,
    const envoy_dynamic_module_type_module_buffer* metadata_pairs, size_t metadata_pairs_per_host,
    size_t count, envoy_dynamic_module_type_cluster_host_envoy_ptr* result_host_ptrs) {
  // `cluster_add_hosts` mutates `priority_set_` and runs member-update callbacks; both are
  // main-thread-only. The previous `ASSERT_IS_MAIN_OR_TEST_THREAD` is compiled out under NDEBUG,
  // so guard explicitly and fail closed.
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(
        "envoy_dynamic_module_callback_cluster_add_hosts must be called on the main thread");
    return false;
  }
  return addHosts(cluster_envoy_ptr, priority, addresses, nullptr, weights, regions, zones,
                  sub_zones, metadata_pairs, metadata_pairs_per_host, count, result_host_ptrs);
}

bool envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr, uint32_t priority,
    const envoy_dynamic_module_type_module_buffer* addresses,
    const envoy_dynamic_module_type_module_buffer* hostnames, const uint32_t* weights,
    const envoy_dynamic_module_type_module_buffer* regions,
    const envoy_dynamic_module_type_module_buffer* zones,
    const envoy_dynamic_module_type_module_buffer* sub_zones,
    const envoy_dynamic_module_type_module_buffer* metadata_pairs, size_t metadata_pairs_per_host,
    size_t count, envoy_dynamic_module_type_cluster_host_envoy_ptr* result_host_ptrs) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames must be called on "
                 "the main thread");
    return false;
  }
  return addHosts(cluster_envoy_ptr, priority, addresses, hostnames, weights, regions, zones,
                  sub_zones, metadata_pairs, metadata_pairs_per_host, count, result_host_ptrs);
}

size_t envoy_dynamic_module_callback_cluster_remove_hosts(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr,
    const envoy_dynamic_module_type_cluster_host_envoy_ptr* host_envoy_ptrs, size_t count) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(
        "envoy_dynamic_module_callback_cluster_remove_hosts must be called on the main thread");
    return 0;
  }
  auto* cluster = getCluster(cluster_envoy_ptr);
  std::vector<Envoy::Upstream::HostSharedPtr> hosts;
  hosts.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    hosts.emplace_back(cluster->findHost(host_envoy_ptrs[i]));
  }
  return cluster->removeHosts(hosts);
}

bool envoy_dynamic_module_callback_cluster_update_host_health(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr,
    envoy_dynamic_module_type_cluster_host_envoy_ptr host_envoy_ptr,
    envoy_dynamic_module_type_host_health health_status) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_update_host_health must be called on the "
                 "main thread");
    return false;
  }
  auto* cluster = getCluster(cluster_envoy_ptr);
  auto host = cluster->findHost(host_envoy_ptr);
  return cluster->updateHostHealth(std::move(host), health_status);
}

envoy_dynamic_module_type_cluster_host_envoy_ptr
envoy_dynamic_module_callback_cluster_find_host_by_address(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr,
    envoy_dynamic_module_type_module_buffer address) {
  // This reads the main thread cross-priority host map, so it is main-thread-only. An
  // `ASSERT_IS_MAIN_OR_TEST_THREAD` would be compiled out under NDEBUG, so guard explicitly and
  // fail closed.
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_find_host_by_address must be called on the "
                 "main thread");
    return nullptr;
  }
  auto* cluster = getCluster(cluster_envoy_ptr);
  std::string address_str(address.ptr, address.length);
  auto host = cluster->findHostByAddress(address_str);
  if (host == nullptr) {
    return nullptr;
  }
  return const_cast<Envoy::Upstream::Host*>(host.get());
}

void envoy_dynamic_module_callback_cluster_pre_init_complete(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_pre_init_complete must be called on the "
                 "main thread");
    return;
  }
  getCluster(cluster_envoy_ptr)->preInitComplete();
}

void envoy_dynamic_module_callback_cluster_use_persistent_host_map(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_use_persistent_host_map must be called on "
                 "the main thread");
    return;
  }
  getCluster(cluster_envoy_ptr)->usePersistentHostMap();
}

bool envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr) {
  if (cluster_config_envoy_ptr == nullptr) {
    return false;
  }
  auto* config = getConfig(cluster_config_envoy_ptr);
  // The cluster creates its host sets right after on_cluster_config_new returns, which is also when
  // stat creation freezes.
  if (config->stat_creation_frozen_) {
    return false;
  }
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions must "
                 "be called on the main thread");
    return false;
  }
  if (!config->persistent_host_partitions_allowed_) {
    config->persistent_host_partitions_refused_ = true;
    return false;
  }
  config->use_persistent_host_partitions_ = true;
  return true;
}

size_t envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  return host_sets[priority]->hostCounts().healthy;
}

envoy_dynamic_module_type_cluster_host_envoy_ptr
envoy_dynamic_module_callback_cluster_lb_get_healthy_host(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index) {
  if (lb_envoy_ptr == nullptr) {
    return nullptr;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return nullptr;
  }
  const auto& healthy_hosts = host_sets[priority]->healthyHosts();
  if (index >= healthy_hosts.size()) {
    return nullptr;
  }
  return const_cast<Envoy::Upstream::Host*>(healthy_hosts[index].get());
}

bool envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority,
    envoy_dynamic_module_type_cluster_host_envoy_ptr* hosts_out, size_t hosts_capacity,
    size_t* hosts_size_out) {
  if (hosts_size_out == nullptr) {
    return false;
  }
  *hosts_size_out = 0;
  if (lb_envoy_ptr == nullptr) {
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& host_set = *host_sets[priority];
  const size_t healthy_count = host_set.hostCounts().healthy;
  *hosts_size_out = healthy_count;
  // Write nothing when the buffer is too small so a caller cannot act on a partial healthy set.
  if (healthy_count > hosts_capacity) {
    return false;
  }
  // The fill loop writes through hosts_out, so reject a null buffer that claims nonzero capacity.
  if (hosts_out == nullptr && healthy_count != 0) {
    return false;
  }
  // A persistent host set is walked directly, so this does not build its flat healthy view.
  if (const auto* persistent = dynamic_cast<const PersistentHostSet*>(&host_set);
      persistent != nullptr) {
    size_t i = 0;
    persistent->forEachHealthyHost([&](const Envoy::Upstream::HostSharedPtr& host) {
      hosts_out[i++] = const_cast<Envoy::Upstream::Host*>(host.get());
    });
    return true;
  }
  const auto& healthy_hosts = host_set.healthyHosts();
  for (size_t i = 0; i < healthy_hosts.size(); i++) {
    hosts_out[i] = const_cast<Envoy::Upstream::Host*>(healthy_hosts[i].get());
  }
  return true;
}

// =============================================================================
// Cluster LB Host Information Callbacks
// =============================================================================

void envoy_dynamic_module_callback_cluster_lb_get_cluster_name(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return;
  }
  const auto& name = getLb(lb_envoy_ptr)->handle()->cluster()->info()->observabilityName();
  result->ptr = name.data();
  result->length = name.size();
}

size_t envoy_dynamic_module_callback_cluster_lb_get_hosts_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  return host_sets[priority]->hostCounts().hosts;
}

size_t envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  return host_sets[priority]->hostCounts().degraded;
}

size_t envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  return getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority().size();
}

bool envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& healthy_hosts = host_sets[priority]->healthyHosts();
  if (index >= healthy_hosts.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& address_str = healthy_hosts[index]->address()->asStringView();
  result->ptr = address_str.data();
  result->length = address_str.size();
  return true;
}

uint32_t envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  const auto& healthy_hosts = host_sets[priority]->healthyHosts();
  if (index >= healthy_hosts.size()) {
    return 0;
  }
  return healthy_hosts[index]->weight();
}

envoy_dynamic_module_type_host_health envoy_dynamic_module_callback_cluster_lb_get_host_health(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index) {
  if (lb_envoy_ptr == nullptr) {
    return envoy_dynamic_module_type_host_health_Unhealthy;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return envoy_dynamic_module_type_host_health_Unhealthy;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return envoy_dynamic_module_type_host_health_Unhealthy;
  }
  switch (hosts[index]->coarseHealth()) {
  case Envoy::Upstream::Host::Health::Unhealthy:
    return envoy_dynamic_module_type_host_health_Unhealthy;
  case Envoy::Upstream::Host::Health::Degraded:
    return envoy_dynamic_module_type_host_health_Degraded;
  case Envoy::Upstream::Host::Health::Healthy:
    return envoy_dynamic_module_type_host_health_Healthy;
  }
  return envoy_dynamic_module_type_host_health_Unhealthy;
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_module_buffer address,
    envoy_dynamic_module_type_host_health* result) {
  if (result == nullptr) {
    return false;
  }
  *result = envoy_dynamic_module_type_host_health_Unhealthy;

  if (lb_envoy_ptr == nullptr || address.ptr == nullptr) {
    return false;
  }
  const auto host_map = getLb(lb_envoy_ptr)->prioritySet().crossPriorityHostMap();
  if (host_map == nullptr) {
    return false;
  }
  const auto& host = host_map->findHost(absl::string_view(address.ptr, address.length));
  if (host == nullptr) {
    return false;
  }
  switch (host->coarseHealth()) {
  case Envoy::Upstream::Host::Health::Unhealthy:
    *result = envoy_dynamic_module_type_host_health_Unhealthy;
    break;
  case Envoy::Upstream::Host::Health::Degraded:
    *result = envoy_dynamic_module_type_host_health_Degraded;
    break;
  case Envoy::Upstream::Host::Health::Healthy:
    *result = envoy_dynamic_module_type_host_health_Healthy;
    break;
  }
  return true;
}

envoy_dynamic_module_type_cluster_host_envoy_ptr
envoy_dynamic_module_callback_cluster_lb_find_host_by_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_module_buffer address) {
  if (lb_envoy_ptr == nullptr || address.ptr == nullptr) {
    return nullptr;
  }
  const auto host_map = getLb(lb_envoy_ptr)->prioritySet().crossPriorityHostMap();
  if (host_map == nullptr) {
    return nullptr;
  }
  const auto& host = host_map->findHost(absl::string_view(address.ptr, address.length));
  if (host == nullptr) {
    return nullptr;
  }
  return const_cast<Envoy::Upstream::Host*>(host.get());
}

envoy_dynamic_module_type_cluster_host_envoy_ptr envoy_dynamic_module_callback_cluster_lb_get_host(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index) {
  if (lb_envoy_ptr == nullptr) {
    return nullptr;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return nullptr;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return nullptr;
  }
  return const_cast<Envoy::Upstream::Host*>(hosts[index].get());
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& address_str = hosts[index]->address()->asStringView();
  result->ptr = address_str.data();
  result->length = address_str.size();
  return true;
}

uint32_t envoy_dynamic_module_callback_cluster_lb_get_host_weight(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return 0;
  }
  return hosts[index]->weight();
}

uint64_t envoy_dynamic_module_callback_cluster_lb_get_host_stat(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_host_stat stat) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return 0;
  }
  return readHostStat(hosts[index]->stats(), stat);
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_locality(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_envoy_buffer* region, envoy_dynamic_module_type_envoy_buffer* zone,
    envoy_dynamic_module_type_envoy_buffer* sub_zone) {
  if (lb_envoy_ptr == nullptr) {
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return false;
  }
  const auto& locality = hosts[index]->locality();
  if (region != nullptr) {
    region->ptr = locality.region().data();
    region->length = locality.region().size();
  }
  if (zone != nullptr) {
    zone->ptr = locality.zone().data();
    zone->length = locality.zone().size();
  }
  if (sub_zone != nullptr) {
    sub_zone->ptr = locality.sub_zone().data();
    sub_zone->length = locality.sub_zone().size();
  }
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_set_host_data(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    uintptr_t data) {
  if (lb_envoy_ptr == nullptr) {
    return false;
  }
  return getLb(lb_envoy_ptr)->setHostData(priority, index, data);
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_data(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    uintptr_t* data) {
  if (lb_envoy_ptr == nullptr || data == nullptr) {
    if (data != nullptr) {
      *data = 0;
    }
    return false;
  }
  return getLb(lb_envoy_ptr)->getHostData(priority, index, data);
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return false;
  }
  const auto* value = getClusterHostMetadataValue(lb_envoy_ptr, priority, index, filter_name, key);
  if (value == nullptr || !value->has_string_value()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& str = value->string_value();
  result->ptr = str.data();
  result->length = str.size();
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer key, double* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  const auto* value = getClusterHostMetadataValue(lb_envoy_ptr, priority, index, filter_name, key);
  if (value == nullptr || !value->has_number_value()) {
    return false;
  }
  *result = value->number_value();
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority, size_t index,
    envoy_dynamic_module_type_module_buffer filter_name,
    envoy_dynamic_module_type_module_buffer key, bool* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  const auto* value = getClusterHostMetadataValue(lb_envoy_ptr, priority, index, filter_name, key);
  if (value == nullptr || !value->has_bool_value()) {
    return false;
  }
  *result = value->bool_value();
  return true;
}

size_t envoy_dynamic_module_callback_cluster_lb_get_locality_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  return host_sets[priority]->healthyHostsPerLocality().get().size();
}

size_t envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority,
    size_t locality_index) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  const auto& localities = host_sets[priority]->healthyHostsPerLocality().get();
  if (locality_index >= localities.size()) {
    return 0;
  }
  return localities[locality_index].size();
}

bool envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority,
    size_t locality_index, size_t host_index, envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& localities = host_sets[priority]->healthyHostsPerLocality().get();
  if (locality_index >= localities.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& hosts = localities[locality_index];
  if (host_index >= hosts.size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& address_str = hosts[host_index]->address()->asStringView();
  result->ptr = address_str.data();
  result->length = address_str.size();
  return true;
}

uint32_t envoy_dynamic_module_callback_cluster_lb_get_locality_weight(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, uint32_t priority,
    size_t locality_index) {
  if (lb_envoy_ptr == nullptr) {
    return 0;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return 0;
  }
  const auto weights = host_sets[priority]->localityWeights();
  if (weights == nullptr || locality_index >= weights->size()) {
    return 0;
  }
  return (*weights)[locality_index];
}

bool envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr, uint64_t* hash_out) {
  if (context_envoy_ptr == nullptr || hash_out == nullptr) {
    return false;
  }
  auto hash = getContext(context_envoy_ptr)->computeHashKey();
  if (hash.has_value()) {
    *hash_out = hash.value();
    return true;
  }
  return false;
}

size_t envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr) {
  if (context_envoy_ptr == nullptr) {
    return 0;
  }
  const auto* headers = getContext(context_envoy_ptr)->downstreamHeaders();
  if (headers == nullptr) {
    return 0;
  }
  return headers->size();
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_envoy_http_header* result_headers) {
  if (context_envoy_ptr == nullptr || result_headers == nullptr) {
    return false;
  }
  const auto* headers = getContext(context_envoy_ptr)->downstreamHeaders();
  if (headers == nullptr) {
    return false;
  }
  size_t i = 0;
  headers->iterate([&i, &result_headers](
                       const Envoy::Http::HeaderEntry& header) -> Envoy::Http::HeaderMap::Iterate {
    auto& key = header.key();
    result_headers[i].key_ptr = const_cast<char*>(key.getStringView().data());
    result_headers[i].key_length = key.size();
    auto& value = header.value();
    result_headers[i].value_ptr = const_cast<char*>(value.getStringView().data());
    result_headers[i].value_length = value.size();
    i++;
    return Envoy::Http::HeaderMap::Iterate::Continue;
  });
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* result_buffer, size_t index, size_t* optional_size) {
  if (context_envoy_ptr == nullptr || result_buffer == nullptr) {
    if (result_buffer != nullptr) {
      *result_buffer = {.ptr = nullptr, .length = 0};
    }
    if (optional_size != nullptr) {
      *optional_size = 0;
    }
    return false;
  }
  const auto* headers = getContext(context_envoy_ptr)->downstreamHeaders();
  if (headers == nullptr) {
    *result_buffer = {.ptr = nullptr, .length = 0};
    if (optional_size != nullptr) {
      *optional_size = 0;
    }
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  const auto values = headers->get(Envoy::Http::LowerCaseString(key_view));
  if (optional_size != nullptr) {
    *optional_size = values.size();
  }
  if (index >= values.size()) {
    *result_buffer = {.ptr = nullptr, .length = 0};
    return false;
  }
  const auto value = values[index]->value().getStringView();
  *result_buffer = {.ptr = const_cast<char*>(value.data()), .length = value.size()};
  return true;
}

uint32_t envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr) {
  if (context_envoy_ptr == nullptr) {
    return 0;
  }
  return getContext(context_envoy_ptr)->hostSelectionRetryCount();
}

bool envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr, uint32_t priority,
    size_t index) {
  if (lb_envoy_ptr == nullptr || context_envoy_ptr == nullptr) {
    return false;
  }
  const auto& host_sets = getLb(lb_envoy_ptr)->prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->healthyHosts();
  if (index >= hosts.size()) {
    return false;
  }
  return getContext(context_envoy_ptr)->shouldSelectAnotherHost(*hosts[index]);
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address, bool* strict) {
  if (context_envoy_ptr == nullptr || address == nullptr || strict == nullptr) {
    return false;
  }
  Envoy::OptRef<const Envoy::Upstream::LoadBalancerContext::OverrideHost> override_host =
      getContext(context_envoy_ptr)->overrideHostToSelect();
  if (!override_host.has_value()) {
    return false;
  }
  const std::string& host_address = override_host->host;
  address->ptr = const_cast<char*>(host_address.data());
  address->length = host_address.size();
  *strict = override_host->strict;
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result_buffer) {
  if (context_envoy_ptr == nullptr || result_buffer == nullptr) {
    return false;
  }
  const auto* connection = getContext(context_envoy_ptr)->downstreamConnection();
  if (connection == nullptr) {
    return false;
  }
  auto sni = connection->requestedServerName();
  if (sni.empty()) {
    return false;
  }
  result_buffer->ptr = const_cast<char*>(sni.data());
  result_buffer->length = sni.size();
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  if (context_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  auto filter_state =
      stream_info->filterState()->getDataReadOnly<Envoy::Router::StringAccessor>(key_view);
  if (!filter_state) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "key '{}' not found in filter state", key_view);
    return false;
  }
  absl::string_view str = filter_state->asString();
  *result = {const_cast<char*>(str.data()), str.size()};
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  if (context_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }

  absl::string_view key_view(key.ptr, key.length);
  const auto* object = stream_info->filterState()->getDataReadOnlyGeneric(key_view);
  if (object == nullptr) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "key '{}' not found in filter state", key_view);
    return false;
  }

  auto serialized = object->serializeAsString();
  if (!serialized.has_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "filter state object for key '{}' does not support serialization",
                        key_view);
    return false;
  }

  // Stash the serialized value so its address stays valid for the whole host selection callback.
  // ClusterLbFilterStateScratchGuard clears the storage when the callback returns.
  const std::string& stored =
      cluster_lb_filter_state_scratch.emplace_back(std::move(serialized.value()));
  result->ptr = const_cast<char*>(stored.data());
  result->length = stored.size();
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  return ContextAccessor::setFilterStateBytes(
      *stream_info, absl::string_view(key.ptr, key.length),
      absl::string_view(value.ptr, value.length),
      Envoy::StreamInfo::FilterState::LifeSpan::FilterChain);
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }

  return ContextAccessor::setFilterStateTyped(
      *stream_info, absl::string_view(key.ptr, key.length),
      absl::string_view(value.ptr, value.length),
      Envoy::StreamInfo::FilterState::LifeSpan::FilterChain);
}

uint64_t envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_cluster_host_envoy_ptr host_envoy_ptr,
    envoy_dynamic_module_type_host_stat stat) {
  if (context_envoy_ptr == nullptr || host_envoy_ptr == nullptr) {
    return 0;
  }
  const auto* host = static_cast<const Envoy::Upstream::Host*>(host_envoy_ptr);
  return readHostStat(host->stats(), stat);
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    double value) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  ContextAccessor::setDynamicMetadataNumber(*stream_info, absl::string_view(ns.ptr, ns.length),
                                            absl::string_view(key.ptr, key.length), value);
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_module_buffer value) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  ContextAccessor::setDynamicMetadataString(*stream_info, absl::string_view(ns.ptr, ns.length),
                                            absl::string_view(key.ptr, key.length),
                                            absl::string_view(value.ptr, value.length));
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_key_value_pair* entries, size_t entries_size) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  ContextAccessor::setDynamicMetadataStringBatch(*stream_info, absl::string_view(ns.ptr, ns.length),
                                                 entries, entries_size);
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    envoy_dynamic_module_type_module_buffer serialized_struct) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  if (!isValidModuleBuffer(ns) || !isValidModuleBuffer(serialized_struct)) {
    return false;
  }
  return ContextAccessor::setDynamicMetadataStruct(
      *stream_info, absl::string_view(ns.ptr, ns.length),
      absl::string_view(serialized_struct.ptr, serialized_struct.length));
}

bool envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    envoy_dynamic_module_type_module_buffer serialized_any) {
  if (context_envoy_ptr == nullptr) {
    return false;
  }
  auto* stream_info = getContext(context_envoy_ptr)->requestStreamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  if (!isValidModuleBuffer(ns) || !isValidModuleBuffer(serialized_any)) {
    return false;
  }
  return ContextAccessor::setDynamicTypedMetadata(
      *stream_info, absl::string_view(ns.ptr, ns.length),
      absl::string_view(serialized_any.ptr, serialized_any.length));
}

envoy_dynamic_module_type_cluster_scheduler_module_ptr
envoy_dynamic_module_callback_cluster_scheduler_new(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr) {
  return Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterScheduler::create(
      getCluster(cluster_envoy_ptr));
}

void envoy_dynamic_module_callback_cluster_scheduler_delete(
    envoy_dynamic_module_type_cluster_scheduler_module_ptr scheduler_module_ptr) {
  delete static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterScheduler*>(
      scheduler_module_ptr);
}

void envoy_dynamic_module_callback_cluster_scheduler_commit(
    envoy_dynamic_module_type_cluster_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  auto* scheduler =
      static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterScheduler*>(
          scheduler_module_ptr);
  scheduler->commit(event_id);
}

void envoy_dynamic_module_callback_cluster_run_on_all_workers(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr, uint64_t event_id) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_run_on_all_workers must be called on the "
                 "main thread");
    return;
  }
  getCluster(cluster_envoy_ptr)->runOnAllWorkers(event_id);
}

void envoy_dynamic_module_callback_cluster_worker_slot_set(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr,
    envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data_module_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_worker_slot_set must be called on the "
                 "main thread");
    return;
  }
  getCluster(cluster_envoy_ptr)->workerSlotSet(data_module_ptr);
}

envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr
envoy_dynamic_module_callback_cluster_worker_slot_get(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr) {
  // Callable from any thread with a TLS registration; the registered-thread guard lives inside
  // DynamicModuleCluster::workerSlotGet().
  return getCluster(cluster_envoy_ptr)->workerSlotGet();
}

void envoy_dynamic_module_callback_cluster_get_name(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  const auto& name = getCluster(cluster_envoy_ptr)->clusterName();
  result->ptr = name.data();
  result->length = name.size();
}

// =============================================================================
// Cluster Worker Timer Callbacks
// =============================================================================

envoy_dynamic_module_type_cluster_worker_timer_module_ptr
envoy_dynamic_module_callback_cluster_worker_timer_new(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr) {
  using Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterWorkerTimer;
  using Envoy::Extensions::Clusters::DynamicModules::DynamicModuleLoadBalancer;
  auto* lb = getLb(lb_envoy_ptr);
  if (lb == nullptr) {
    return nullptr;
  }
  Envoy::Event::Dispatcher* dispatcher = lb->workerDispatcher();
  if (dispatcher == nullptr) {
    // No choose_host has captured a worker dispatcher on this worker yet.
    return nullptr;
  }
  // Allocate the timer wrapper first so we can capture a stable heap pointer in the callback.
  auto* timer_wrapper = new DynamicModuleClusterWorkerTimer();
  // Timer create, fire, and delete all run on this worker thread. The empty lambda validates that
  // the load balancer is still registered (defends against a module that leaks the timer past
  // on_cluster_lb_destroy) while holding the registry lock only for that check; the module hook
  // runs outside the lock. A load balancer observed live here cannot be freed during the call,
  // since its destruction would run on this same worker thread.
  timer_wrapper->setTimer(dispatcher->createTimer([lb, timer_wrapper]() {
    if (!DynamicModuleLoadBalancer::withActiveInstance(lb,
                                                       [](const DynamicModuleLoadBalancer&) {})) {
      return;
    }
    const auto& config = lb->config();
    if (config->on_cluster_worker_timer_fired_ != nullptr) {
      config->on_cluster_worker_timer_fired_(lb, lb->inModuleLb(),
                                             static_cast<void*>(timer_wrapper));
    }
  }));
  return static_cast<void*>(timer_wrapper);
}

void envoy_dynamic_module_callback_cluster_worker_timer_enable(
    envoy_dynamic_module_type_cluster_worker_timer_module_ptr timer_ptr,
    uint64_t delay_milliseconds) {
  auto* timer =
      static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterWorkerTimer*>(
          timer_ptr);
  timer->timer().enableTimer(std::chrono::milliseconds(delay_milliseconds));
}

void envoy_dynamic_module_callback_cluster_worker_timer_disable(
    envoy_dynamic_module_type_cluster_worker_timer_module_ptr timer_ptr) {
  auto* timer =
      static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterWorkerTimer*>(
          timer_ptr);
  timer->timer().disableTimer();
}

bool envoy_dynamic_module_callback_cluster_worker_timer_enabled(
    envoy_dynamic_module_type_cluster_worker_timer_module_ptr timer_ptr) {
  auto* timer =
      static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterWorkerTimer*>(
          timer_ptr);
  return timer->timer().enabled();
}

void envoy_dynamic_module_callback_cluster_worker_timer_delete(
    envoy_dynamic_module_type_cluster_worker_timer_module_ptr timer_ptr) {
  // The underlying `Event::Timer` is removed from the worker dispatcher's timer list in its
  // destructor, which is only safe on that worker thread. Guard explicitly since the
  // ASSERT-based thread check is compiled out under NDEBUG.
  if (Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_worker_timer_delete must be called "
                 "on a worker thread");
    return;
  }
  delete static_cast<Envoy::Extensions::Clusters::DynamicModules::DynamicModuleClusterWorkerTimer*>(
      timer_ptr);
}

// =============================================================================
// Metrics Callbacks
// =============================================================================

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_define_counter(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* counter_id_ptr) {
  auto* config = getConfig(cluster_config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Counter& c =
        Envoy::Stats::Utility::counterFromStatNames(config->metrics().scope(), {main_stat_name});
    *counter_id_ptr = config->metrics().addCounter(MetricRegistry::CounterHandle(c));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *counter_id_ptr = config->metrics().addCounterVec(
      MetricRegistry::CounterVecHandle(main_stat_name, std::move(label_names_vec)));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_increment_counter(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = getConfig(cluster_config_envoy_ptr);

  if (label_values_length == 0) {
    auto counter = config->metrics().getCounterById(id);
    if (!counter.has_value()) {
      if (config->metrics().getCounterVecById(id).has_value()) {
        return envoy_dynamic_module_type_metrics_result_InvalidLabels;
      }
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    counter->add(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto counter = config->metrics().getCounterVecById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != counter->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForClusterMetric(dynamic_pool, counter->labelNames(), label_values,
                                        label_values_length);
  counter->add(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

// -----------------------------------------------------------------------------
// Resolved metric handles
// -----------------------------------------------------------------------------
// Resolve a label tuple once to a child metric reference, then record by handle with no per-call
// allocation or name build. See abi.h for the lifetime contract.

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr* counter_ptr) {
  return resolveClusterMetric(
      cluster_config_envoy_ptr, id, label_values, label_values_length,
      [](const auto& config, size_t metric_id) {
        return config.metrics().getCounterVecById(metric_id);
      },
      [counter_ptr](const auto& vec, Envoy::Stats::Scope& scope, const auto& tags) {
        *counter_ptr = &vec.resolve(scope, tags);
      });
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_resolve_gauge_vec(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr* gauge_ptr) {
  return resolveClusterMetric(
      cluster_config_envoy_ptr, id, label_values, label_values_length,
      [](const auto& config, size_t metric_id) {
        return config.metrics().getGaugeVecById(metric_id);
      },
      [gauge_ptr](const auto& vec, Envoy::Stats::Scope& scope, const auto& tags) {
        *gauge_ptr = &vec.resolve(scope, tags);
      });
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_resolve_histogram_vec(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr* histogram_ptr) {
  return resolveClusterMetric(
      cluster_config_envoy_ptr, id, label_values, label_values_length,
      [](const auto& config, size_t metric_id) {
        return config.metrics().getHistogramVecById(metric_id);
      },
      [histogram_ptr](const auto& vec, Envoy::Stats::Scope& scope, const auto& tags) {
        *histogram_ptr = &vec.resolve(scope, tags);
      });
}

void envoy_dynamic_module_callback_cluster_metric_counter_add(
    envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr counter_envoy_ptr, uint64_t value) {
  if (counter_envoy_ptr == nullptr) {
    return;
  }
  static_cast<Envoy::Stats::Counter*>(counter_envoy_ptr)->add(value);
}

void envoy_dynamic_module_callback_cluster_metric_gauge_set(
    envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr gauge_envoy_ptr, uint64_t value) {
  if (gauge_envoy_ptr == nullptr) {
    return;
  }
  static_cast<Envoy::Stats::Gauge*>(gauge_envoy_ptr)->set(value);
}

void envoy_dynamic_module_callback_cluster_metric_gauge_add(
    envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr gauge_envoy_ptr, uint64_t value) {
  if (gauge_envoy_ptr == nullptr) {
    return;
  }
  static_cast<Envoy::Stats::Gauge*>(gauge_envoy_ptr)->add(value);
}

void envoy_dynamic_module_callback_cluster_metric_gauge_sub(
    envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr gauge_envoy_ptr, uint64_t value) {
  if (gauge_envoy_ptr == nullptr) {
    return;
  }
  static_cast<Envoy::Stats::Gauge*>(gauge_envoy_ptr)->sub(value);
}

void envoy_dynamic_module_callback_cluster_metric_histogram_record(
    envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr histogram_envoy_ptr,
    uint64_t value) {
  if (histogram_envoy_ptr == nullptr) {
    return;
  }
  static_cast<Envoy::Stats::Histogram*>(histogram_envoy_ptr)->recordValue(value);
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_cluster_config_define_gauge(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* gauge_id_ptr) {
  auto* config = getConfig(cluster_config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);
  Envoy::Stats::Gauge::ImportMode import_mode = Envoy::Stats::Gauge::ImportMode::Accumulate;

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Gauge& g = Envoy::Stats::Utility::gaugeFromStatNames(
        config->metrics().scope(), {main_stat_name}, import_mode);
    *gauge_id_ptr = config->metrics().addGauge(MetricRegistry::GaugeHandle(g));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *gauge_id_ptr = config->metrics().addGaugeVec(
      MetricRegistry::GaugeVecHandle(main_stat_name, std::move(label_names_vec), import_mode));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_cluster_config_set_gauge(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = getConfig(cluster_config_envoy_ptr);

  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      if (config->metrics().getGaugeVecById(id).has_value()) {
        return envoy_dynamic_module_type_metrics_result_InvalidLabels;
      }
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->set(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForClusterMetric(dynamic_pool, gauge->labelNames(), label_values,
                                        label_values_length);
  gauge->set(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_increment_gauge(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = getConfig(cluster_config_envoy_ptr);

  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      if (config->metrics().getGaugeVecById(id).has_value()) {
        return envoy_dynamic_module_type_metrics_result_InvalidLabels;
      }
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->increase(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForClusterMetric(dynamic_pool, gauge->labelNames(), label_values,
                                        label_values_length);
  gauge->increase(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_decrement_gauge(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = getConfig(cluster_config_envoy_ptr);

  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      if (config->metrics().getGaugeVecById(id).has_value()) {
        return envoy_dynamic_module_type_metrics_result_InvalidLabels;
      }
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->decrease(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForClusterMetric(dynamic_pool, gauge->labelNames(), label_values,
                                        label_values_length);
  gauge->decrease(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_define_histogram(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* histogram_id_ptr) {
  auto* config = getConfig(cluster_config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);
  Envoy::Stats::Histogram::Unit unit = Envoy::Stats::Histogram::Unit::Unspecified;

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Histogram& h = Envoy::Stats::Utility::histogramFromStatNames(
        config->metrics().scope(), {main_stat_name}, unit);
    *histogram_id_ptr = config->metrics().addHistogram(MetricRegistry::HistogramHandle(h));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *histogram_id_ptr = config->metrics().addHistogramVec(
      MetricRegistry::HistogramVecHandle(main_stat_name, std::move(label_names_vec), unit));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_cluster_config_record_histogram_value(
    envoy_dynamic_module_type_cluster_config_envoy_ptr cluster_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = getConfig(cluster_config_envoy_ptr);

  if (label_values_length == 0) {
    auto histogram = config->metrics().getHistogramById(id);
    if (!histogram.has_value()) {
      if (config->metrics().getHistogramVecById(id).has_value()) {
        return envoy_dynamic_module_type_metrics_result_InvalidLabels;
      }
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    histogram->recordValue(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto histogram = config->metrics().getHistogramVecById(id);
  if (!histogram.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != histogram->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForClusterMetric(dynamic_pool, histogram->labelNames(), label_values,
                                        label_values_length);
  histogram->recordValue(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

void envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr,
    envoy_dynamic_module_type_cluster_host_envoy_ptr host,
    envoy_dynamic_module_type_module_buffer details) {
  using Envoy::Extensions::Clusters::DynamicModules::DynamicModuleCluster;
  using Envoy::Extensions::Clusters::DynamicModules::DynamicModuleLoadBalancer;
  auto* lb_raw = static_cast<DynamicModuleLoadBalancer*>(lb_envoy_ptr);

  // Copy the details string on the calling thread. The pointer is not valid after we return.
  std::string details_str;
  if (details.ptr != nullptr && details.length > 0) {
    details_str.assign(details.ptr, details.length);
  }

  // The module may invoke this callback on any thread and race the load balancer destructor, so
  // the raw pointer is validated against the live registry before anything is read through it.
  Envoy::Extensions::Clusters::DynamicModules::DynamicModuleAsyncHostSelectionRegistrySharedPtr
      selections;
  std::weak_ptr<DynamicModuleCluster> cluster;
  const bool found = DynamicModuleLoadBalancer::withActiveInstance(
      lb_raw, [&](const DynamicModuleLoadBalancer& lb) {
        selections = lb.asyncSelections();
        cluster = lb.handle()->cluster()->weak_from_this();
      });
  if (!found) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "async host selection for context {} completed after its load balancer "
                        "was destroyed, dropped",
                        context_envoy_ptr);
    return;
  }

  // Look the completing selection up by its own context. A load balancer serves many concurrent
  // selections, so reading a single shared flag here would let a cancellation on one selection
  // drop the completion of another. An absent entry means this selection was already completed or
  // cancelled and its `cancelable` destroyed, so the context must not be touched.
  std::shared_ptr<std::atomic<bool>> cancelled = selections->find(context_envoy_ptr);
  if (cancelled == nullptr) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "async host selection for context {} completed with no selection in "
                        "flight, dropped",
                        context_envoy_ptr);
    return;
  }

  // Post even when the module completes on the load balancer's thread, so the router never runs on
  // a module thread or inside choose_host. The post claims the selection when it runs, since the
  // router may cancel first and the module may complete twice, and the cluster is held weakly, so a
  // post destroyed unrun at server teardown cannot tear it down.
  selections->postToLoadBalancerThread(
      [context_envoy_ptr, host, details_str = std::move(details_str),
       cancelled = std::move(cancelled), cluster = std::move(cluster)]() mutable {
        if (cancelled->exchange(true, std::memory_order_acq_rel)) {
          ENVOY_LOG_TO_LOGGER(
              Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
              "async host selection for context {} ended before its result ran, dropped",
              context_envoy_ptr);
          return;
        }
        // A cluster destroyed before the post ran resolves no host, and the router fails the
        // request.
        Envoy::Upstream::HostConstSharedPtr host_shared;
        if (host != nullptr) {
          if (const std::shared_ptr<DynamicModuleCluster> cluster_shared = cluster.lock();
              cluster_shared != nullptr) {
            host_shared = cluster_shared->findHost(host);
          }
        }
        getContext(context_envoy_ptr)
            ->onAsyncHostSelection(std::move(host_shared), std::move(details_str));
      });
}

void envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr,
    envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_envoy_ptr, uint64_t token) {
  using Envoy::Extensions::Clusters::DynamicModules::ClusterLbFilterStateScratchGuard;
  using Envoy::Extensions::Clusters::DynamicModules::DynamicModuleLoadBalancer;
  auto* lb_raw = static_cast<DynamicModuleLoadBalancer*>(lb_envoy_ptr);

  // As in the completion above, the raw pointer is validated against the live registry before
  // anything is read through it, since the module may call this on any thread.
  Envoy::Extensions::Clusters::DynamicModules::DynamicModuleAsyncHostSelectionRegistrySharedPtr
      selections;
  const bool found = DynamicModuleLoadBalancer::withActiveInstance(
      lb_raw, [&](const DynamicModuleLoadBalancer& lb) { selections = lb.asyncSelections(); });
  if (!found) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "async host selection resume for context {} arrived after its load "
                        "balancer was destroyed, dropped",
                        context_envoy_ptr);
    return;
  }
  std::shared_ptr<std::atomic<bool>> cancelled = selections->find(context_envoy_ptr);
  if (cancelled == nullptr) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "async host selection resume for context {} has no selection in flight, "
                        "dropped",
                        context_envoy_ptr);
    return;
  }

  // The resume is matched to the selection in flight for this context now, as a completion is. The
  // hook runs on the post, so it never runs on a module thread or inside choose_host. The context
  // is valid there only while that selection is in flight: the router's `cancelable` sets the flag
  // on cancel and on destruction, both on this thread and before the context goes away. The
  // registry must still map the context to that selection's flag, so a selection that started on
  // the same context after this call is not resumed. The resume claims nothing, since the module
  // completes on its own.
  selections->postToLoadBalancerThread(
      [lb_raw, context_envoy_ptr, token, selections, cancelled = std::move(cancelled)]() {
        if (cancelled->load(std::memory_order_acquire) ||
            !selections->inFlight(context_envoy_ptr, cancelled.get())) {
          return;
        }
        // `lb_raw` owned `selections` when the module called, and each load balancer owns its own
        // registry, so a live registry means `lb_raw` is alive. A destroyed one posted a no-host
        // result for this selection.
        if (!selections->loadBalancerLive()) {
          return;
        }
        const auto hook = lb_raw->config()->on_cluster_lb_resume_host_selection_;
        if (hook == nullptr) {
          // Nothing will finish the selection, so fail it now instead of leaving the stream to its
          // timeout. The flag was clear above and this thread runs every end of the selection, so
          // claiming it here cannot race.
          cancelled->store(true, std::memory_order_release);
          getContext(context_envoy_ptr)
              ->onAsyncHostSelection(nullptr, "async_host_selection_resume_unhandled");
          return;
        }
        // The hook runs outside the instance lock, since the module may complete or resume from
        // inside it. A load balancer seen live here cannot be destroyed during the call, since its
        // destruction runs on this thread. Filter state views the module reads live only as long as
        // the hook, as in chooseHost.
        ClusterLbFilterStateScratchGuard filter_state_scratch_guard;
        hook(lb_raw, lb_raw->inModuleLb(), context_envoy_ptr, token);
      });
}

// =============================================================================
// HTTP Callout Callback
// =============================================================================

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_cluster_http_callout(
    envoy_dynamic_module_type_cluster_envoy_ptr cluster_envoy_ptr, uint64_t* callout_id_out,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_cluster_http_callout must be called on the main "
                 "thread");
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }
  auto* cluster = getCluster(cluster_envoy_ptr);

  Envoy::Http::RequestHeaderMapPtr header_map = Envoy::Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; ++i) {
    header_map->addCopy(
        Envoy::Http::LowerCaseString(std::string(headers[i].key_ptr, headers[i].key_length)),
        std::string(headers[i].value_ptr, headers[i].value_length));
  }

  if (header_map->Path() == nullptr || header_map->Method() == nullptr ||
      header_map->Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  Envoy::Http::RequestMessagePtr message =
      std::make_unique<Envoy::Http::RequestMessageImpl>(std::move(header_map));

  if (body.length > 0 && body.ptr != nullptr) {
    message->body().add(absl::string_view(body.ptr, body.length));
  }

  return cluster->sendHttpCallout(callout_id_out,
                                  absl::string_view(cluster_name.ptr, cluster_name.length),
                                  std::move(message), timeout_milliseconds);
}

bool envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, size_t index, bool is_added,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    if (result != nullptr) {
      result->ptr = nullptr;
      result->length = 0;
    }
    return false;
  }
  const auto* hosts =
      is_added ? getLb(lb_envoy_ptr)->hostsAdded() : getLb(lb_envoy_ptr)->hostsRemoved();
  if (hosts == nullptr || index >= hosts->size()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  const auto& address_str = (*hosts)[index]->address()->asStringView();
  result->ptr = address_str.data();
  result->length = address_str.size();
  return true;
}

envoy_dynamic_module_type_cluster_host_envoy_ptr
envoy_dynamic_module_callback_cluster_lb_get_member_update_host(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, size_t index, bool is_added) {
  if (lb_envoy_ptr == nullptr) {
    return nullptr;
  }
  const auto* hosts =
      is_added ? getLb(lb_envoy_ptr)->hostsAdded() : getLb(lb_envoy_ptr)->hostsRemoved();
  if (hosts == nullptr || index >= hosts->size()) {
    return nullptr;
  }
  return const_cast<Envoy::Upstream::Host*>((*hosts)[index].get());
}

bool envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, size_t index, bool is_added,
    envoy_dynamic_module_type_packed_address* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  const auto* hosts =
      is_added ? getLb(lb_envoy_ptr)->hostsAdded() : getLb(lb_envoy_ptr)->hostsRemoved();
  if (hosts == nullptr || index >= hosts->size()) {
    return false;
  }
  // Null for a pipe (non-IP) address; the packed representation only covers IP addresses.
  const auto* ip = (*hosts)[index]->address()->ip();
  if (ip == nullptr) {
    return false;
  }
  std::memset(result->address_bytes, 0, sizeof(result->address_bytes));
  // Both accessors return the address in network byte order, read straight from the sockaddr; see
  // Ipv4/Ipv6Instance in source/common/network/address_impl.{h,cc}.
  switch (ip->version()) {
  case Envoy::Network::Address::IpVersion::v4: {
    result->family = 4;
    const uint32_t v4 = ip->ipv4()->address();
    Envoy::safeMemcpyUnsafeDst(result->address_bytes, &v4);
    break;
  }
  case Envoy::Network::Address::IpVersion::v6: {
    result->family = 6;
    const absl::uint128 v6 = ip->ipv6()->address();
    Envoy::safeMemcpyUnsafeDst(result->address_bytes, &v6);
    break;
  }
  default:
    IS_ENVOY_BUG("unexpected IP version in cluster LB packed address getter");
    return false;
  }
  result->port = static_cast<uint16_t>(ip->port());
  return true;
}

bool envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, size_t* result) {
  if (lb_envoy_ptr == nullptr || result == nullptr) {
    return false;
  }
  const auto* hosts = getLb(lb_envoy_ptr)->healthChangedHosts();
  if (hosts == nullptr) {
    return false;
  }
  *result = hosts->size();
  return true;
}

envoy_dynamic_module_type_cluster_host_envoy_ptr
envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
    envoy_dynamic_module_type_cluster_lb_envoy_ptr lb_envoy_ptr, size_t index, uint32_t* priority,
    envoy_dynamic_module_type_host_health* health) {
  if (lb_envoy_ptr == nullptr || priority == nullptr || health == nullptr) {
    return nullptr;
  }
  const auto* hosts = getLb(lb_envoy_ptr)->healthChangedHosts();
  if (hosts == nullptr || index >= hosts->size()) {
    return nullptr;
  }
  const auto& host = (*hosts)[index];
  *priority = host->priority();
  switch (host->coarseHealth()) {
  case Envoy::Upstream::Host::Health::Unhealthy:
    *health = envoy_dynamic_module_type_host_health_Unhealthy;
    break;
  case Envoy::Upstream::Host::Health::Degraded:
    *health = envoy_dynamic_module_type_host_health_Degraded;
    break;
  case Envoy::Upstream::Host::Health::Healthy:
    *health = envoy_dynamic_module_type_host_health_Healthy;
    break;
  }
  return const_cast<Envoy::Upstream::Host*>(host.get());
}

} // extern "C"
