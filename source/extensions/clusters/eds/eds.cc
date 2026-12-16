#include "source/extensions/clusters/eds/eds.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/utility.h"
#include "source/common/config/api_version.h"
#include "source/common/config/decoded_resource_impl.h"
#include "source/common/grpc/common.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Upstream {

namespace {

// With graceful host removal, returns whether a host removed by service discovery can be retained
// with PENDING_DYNAMIC_REMOVAL, i.e. whether it is actively health checked and strictly healthy.
bool canRetainHost(const Host& host) {
  return !host.disableActiveHealthCheck() && !HostSetImpl::excludedByHealthFlags(host) &&
         host.coarseHealth() == Host::Health::Healthy;
}

// Returns whether the configured locality weights of a priority assign a non-zero weight to at
// least one locality.
bool hasPositiveLocalityWeight(const LocalityWeightsMap& configured_locality_weights) {
  return std::any_of(configured_locality_weights.begin(), configured_locality_weights.end(),
                     [](const auto& locality_weight) { return locality_weight.second != 0; });
}

// Returns whether locality-weighted load balancing may route traffic to a host of a priority, i.e.
// whether locality weighting is not active for the priority or the locality weights assign a
// non-zero weight to the host's locality.
bool isHostInRoutableLocality(const Host& host, const LocalityWeightsMap& locality_weights,
                              bool locality_weighted) {
  if (!locality_weighted) {
    return true;
  }
  const auto weight = locality_weights.find(host.locality());
  return weight != locality_weights.end() && weight->second != 0;
}

// Scales locality weights proportionally into <= UINT32_MAX when combining retained and configured
// locality weights pushes their sum above the per-priority UINT32_MAX bound enforced by
// validateEndpoints() for hash-based load balancers.
void scaleLocalityWeightsIfNeeded(LocalityWeightsMap& locality_weights_map) {
  constexpr uint64_t max_weight = std::numeric_limits<uint32_t>::max();
  uint64_t total_weight = 0;
  uint64_t positive_count = 0;
  for (const auto& [_, weight] : locality_weights_map) {
    if (weight != 0) {
      total_weight += weight;
      ++positive_count;
    }
  }
  if (total_weight <= max_weight) {
    return;
  }
  if (positive_count >= max_weight) {
    // Even assigning the minimum positive weight (1) to every positively weighted locality cannot
    // fit within UINT32_MAX, so clamp each positive weight to 1.
    for (auto& [_, weight] : locality_weights_map) {
      if (weight != 0) {
        weight = 1;
      }
    }
    return;
  }
  // Reserve weight 1 for each positively weighted locality so no non-zero locality rounds down to
  // 0 and loses traffic, then distribute the remaining (max_weight - positive_count) budget
  // proportionally to each locality's excess weight (weight - 1) out of
  // (total_weight - positive_count). Since both factors are < 2^32, the uint64_t product cannot
  // overflow and the floor-rounded sum is guaranteed <= UINT32_MAX.
  for (auto& [_, weight] : locality_weights_map) {
    if (weight != 0) {
      weight = 1 + static_cast<uint32_t>(
                       (static_cast<uint64_t>(weight - 1) * (max_weight - positive_count)) /
                       (total_weight - positive_count));
    }
  }
}

// With graceful host removal, returns the unscaled locality weights to retain for a priority so
// that hosts retained with PENDING_DYNAMIC_REMOVAL remain reachable by locality-weighted load
// balancing. A locality with retained hosts keeps its previous non-zero weight unless the updated
// configuration assigns it a non-zero weight.
LocalityWeightsMap retainedLocalityWeights(const HostVector& hosts,
                                           const LocalityWeightsMap& configured_locality_weights,
                                           const LocalityWeightsMap& previous_configured_weights,
                                           const LocalityWeightsMap& previous_retained_weights) {
  LocalityWeightsMap retained_locality_weights;
  absl::flat_hash_set<envoy::config::core::v3::Locality, LocalityHash, LocalityEqualTo>
      retained_localities;
  for (const HostSharedPtr& host : hosts) {
    if (host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
      retained_localities.insert(host->locality());
    }
  }

  for (const auto& locality : retained_localities) {
    const auto configured_weight = configured_locality_weights.find(locality);
    if (configured_weight != configured_locality_weights.end() && configured_weight->second != 0) {
      continue;
    }
    uint32_t previous_weight = 0;
    if (const auto prev = previous_configured_weights.find(locality);
        prev != previous_configured_weights.end() && prev->second != 0) {
      previous_weight = prev->second;
    } else if (const auto prev_retained = previous_retained_weights.find(locality);
               prev_retained != previous_retained_weights.end() && prev_retained->second != 0) {
      previous_weight = prev_retained->second;
    }
    if (previous_weight != 0) {
      retained_locality_weights[locality] = previous_weight;
    }
  }
  return retained_locality_weights;
}

LocalityWeightsSharedPtr
buildLocalityWeightsForBuckets(const std::vector<HostVector>& buckets,
                               const LocalityWeightsMap& configured_locality_weights,
                               const LocalityWeightsMap& retained_locality_weights) {
  LocalityWeightsMap combined = configured_locality_weights;
  for (const auto& [locality, weight] : retained_locality_weights) {
    combined[locality] = weight;
  }
  if (!retained_locality_weights.empty()) {
    scaleLocalityWeightsIfNeeded(combined);
  }
  auto weights = std::make_shared<LocalityWeights>();
  weights->reserve(buckets.size());
  for (const HostVector& bucket : buckets) {
    if (bucket.empty()) {
      weights->push_back(0);
      continue;
    }
    const auto it = combined.find(bucket[0]->locality());
    weights->push_back(it != combined.end() ? it->second : 0);
  }
  return weights;
}

struct PriorityWarmupState {
  bool has_warming_host{};
  bool meets_panic_threshold{};
  size_t max_retained_hosts{};
};

// Evaluates whether a priority has warming hosts, whether its healthy non-retained routable hosts
// meet the cluster's healthy panic threshold, and how many healthy removed hosts may be retained.
// Including warming (PENDING_ACTIVE_HC) hosts in eligible_hosts ensures that dropping retained
// hosts never leaves the priority below the load balancer's healthy panic threshold even if all
// remaining warming hosts fail their initial active health check. Capping retained hosts to
// eligible_hosts - healthy_hosts bounds retained state during rapid EDS churn while keeping healthy
// capacity up to 100% of the priority's eligible advertised size.
PriorityWarmupState
evaluatePriorityWarmupState(const HostVector& hosts,
                            const LocalityWeightsMap& configured_locality_weights,
                            bool locality_weighted, uint64_t panic_threshold_percent) {
  PriorityWarmupState state;
  size_t eligible_hosts = 0;
  size_t healthy_hosts = 0;
  for (const HostSharedPtr& host : hosts) {
    if (host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL) ||
        !isHostInRoutableLocality(*host, configured_locality_weights, locality_weighted)) {
      continue;
    }
    if (HostSetImpl::excludedByHealthFlags(*host)) {
      // Hosts excluded by immediate HC failure or EDS draining (or any other non-warming
      // exclusion) are omitted from panic threshold and warm-up calculations, whereas
      // PENDING_ACTIVE_HC hosts are warming up and remain in eligible_hosts.
      if (!host->healthFlagGet(Host::HealthFlag::PENDING_ACTIVE_HC) ||
          host->healthFlagGet(Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL) ||
          host->healthFlagGet(Host::HealthFlag::EDS_STATUS_DRAINING)) {
        continue;
      }
      if (!host->disableActiveHealthCheck() &&
          !host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK) &&
          !host->healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH)) {
        state.has_warming_host = true;
      }
      ++eligible_hosts;
      continue;
    }
    ++eligible_hosts;
    if (host->coarseHealth() == Host::Health::Healthy) {
      ++healthy_hosts;
    }
  }
  state.meets_panic_threshold = healthy_hosts > 0 && uint64_t{100} * healthy_hosts >=
                                                         panic_threshold_percent * eligible_hosts;
  state.max_retained_hosts =
      (state.has_warming_host && !state.meets_panic_threshold && eligible_hosts > healthy_hosts)
          ? eligible_hosts - healthy_hosts
          : 0;
  return state;
}

} // namespace

absl::StatusOr<std::unique_ptr<EdsClusterImpl>>
EdsClusterImpl::create(const envoy::config::cluster::v3::Cluster& cluster,
                       ClusterFactoryContext& cluster_context) {
  absl::Status creation_status = absl::OkStatus();
  std::unique_ptr<EdsClusterImpl> ret =
      absl::WrapUnique(new EdsClusterImpl(cluster, cluster_context, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

EdsClusterImpl::EdsClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                               ClusterFactoryContext& cluster_context,
                               absl::Status& creation_status)
    : BaseDynamicClusterImpl(cluster, cluster_context, creation_status),
      resource_type_helper_(cluster_context.messageValidationVisitor(), "cluster_name"),
      local_info_(cluster_context.serverFactoryContext().localInfo()),
      main_thread_dispatcher_(cluster_context.serverFactoryContext().mainThreadDispatcher()),
      eds_resources_cache_(
          cluster_context.serverFactoryContext().clusterManager().edsResourcesCache()) {
  RETURN_ONLY_IF_NOT_OK_REF(creation_status);
  if (info_->lbConfig().has_healthy_panic_threshold()) {
    // PGV validates the [0.0, 100.0] range on Percent, but does not reject NaN; return an error
    // status here instead of letting PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT throw.
    if (std::isnan(info_->lbConfig().healthy_panic_threshold().value())) {
      creation_status = absl::InvalidArgumentError("Value not in the 0..100 range.");
      return;
    }
  }
  default_healthy_panic_percent_ = PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT(
      info_->lbConfig(), healthy_panic_threshold, 100, 50);
  Event::Dispatcher& dispatcher = cluster_context.serverFactoryContext().mainThreadDispatcher();
  assignment_timeout_ = dispatcher.createTimer([this]() -> void { onAssignmentTimeout(); });
  const auto& eds_config = cluster.eds_cluster_config().eds_config();
  if (Config::SubscriptionFactory::isPathBasedConfigSource(
          eds_config.config_source_specifier_case())) {
    initialize_phase_ = InitializePhase::Primary;
  } else {
    initialize_phase_ = InitializePhase::Secondary;
  }
  const auto resource_name = resource_type_helper_.getResourceName();
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.xdstp_based_config_singleton_subscriptions")) {
    subscription_ = THROW_OR_RETURN_VALUE(
        cluster_context.serverFactoryContext().xdsManager().subscribeToSingletonResource(
            edsServiceName(), eds_config, Grpc::Common::typeUrl(resource_name), info_->statsScope(),
            *this, resource_type_helper_.resourceDecoder(), {}),
        Config::SubscriptionPtr);
  } else {
    subscription_ = THROW_OR_RETURN_VALUE(
        cluster_context.serverFactoryContext()
            .clusterManager()
            .subscriptionFactory()
            .subscriptionFromConfigSource(eds_config, Grpc::Common::typeUrl(resource_name),
                                          info_->statsScope(), *this,
                                          resource_type_helper_.resourceDecoder(), {}),
        Config::SubscriptionPtr);
  }
}

EdsClusterImpl::~EdsClusterImpl() {
  if (using_cached_resource_) {
    // Clear the callback as the subscription is no longer valid.
    eds_resources_cache_->removeCallback(edsServiceName(), this);
  }
}

void EdsClusterImpl::startPreInit() { subscription_->start({edsServiceName()}); }

void EdsClusterImpl::BatchUpdateHelper::batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) {
  absl::flat_hash_set<std::string> all_new_hosts;
  PriorityStateManager priority_state_manager(parent_, parent_.local_info_, &host_update_cb);
  // Snapshot of the current hosts, used to reuse hosts for unchanged endpoints.
  const HostLookupMapConstSharedPtr existing_hosts =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.eds_reuse_unchanged_hosts")
          ? parent_.prioritySet().crossPriorityHostMap()
          : nullptr;
  for (const auto& locality_lb_endpoint : cluster_load_assignment_.endpoints()) {
    priority_state_manager.initializePriorityFor(locality_lb_endpoint);

    if (locality_lb_endpoint.has_leds_cluster_locality_config()) {
      // The locality uses LEDS, fetch its dynamic data, which must be ready, or otherwise
      // the batchUpdate method should not have been called.
      const auto& leds_config = locality_lb_endpoint.leds_cluster_locality_config();

      // The batchUpdate call must be performed after all the endpoints of all localities
      // were received.
      const auto it = parent_.leds_localities_.find(leds_config);
      ASSERT(it != parent_.leds_localities_.end() && it->second->isUpdated());
      for (const auto& [_, lb_endpoint] : it->second->getEndpointsMap()) {
        updateLocalityEndpoints(lb_endpoint, locality_lb_endpoint, priority_state_manager,
                                all_new_hosts, existing_hosts.get());
      }
    } else {
      for (const auto& lb_endpoint : locality_lb_endpoint.lb_endpoints()) {
        updateLocalityEndpoints(lb_endpoint, locality_lb_endpoint, priority_state_manager,
                                all_new_hosts, existing_hosts.get());
      }
    }
  }

  // Track whether we rebuilt any LB structures.
  bool cluster_rebuilt = false;

  // Get the map of all the latest existing hosts, which is used to filter out the existing
  // hosts in the process of updating cluster memberships.
  HostLookupMapConstSharedPtr all_hosts = parent_.prioritySet().crossPriorityHostMap();
  ASSERT(all_hosts != nullptr);

  const uint32_t overprovisioning_factor = PROTOBUF_GET_WRAPPED_OR_DEFAULT(
      cluster_load_assignment_.policy(), overprovisioning_factor, kDefaultOverProvisioningFactor);
  const bool weighted_priority_health =
      cluster_load_assignment_.policy().weighted_priority_health();

  LocalityWeightsMap empty_locality_map;

  // Loop over all priorities that exist in the new configuration.
  auto& priority_state = priority_state_manager.priorityState();
  THROW_IF_NOT_OK(parent_.validateEndpoints(cluster_load_assignment_.endpoints(), priority_state));
  if (parent_.info()->gracefulHostRemoval()) {
    // With graceful host removal, whether removed hosts are retained depends on the hosts of all
    // the priorities, which are therefore all reconciled with the configuration before any of them
    // is updated.
    if (!parent_.updatePrioritiesWithGracefulHostRemoval(
            weighted_priority_health, overprovisioning_factor, priority_state_manager, *all_hosts,
            all_new_hosts)) {
      parent_.info_->configUpdateStats().update_no_rebuild_.inc();
    }
    parent_.onPreInitComplete();
    return;
  }
  for (size_t i = 0; i < priority_state.size(); ++i) {
    if (parent_.locality_weights_map_.size() <= i) {
      parent_.locality_weights_map_.resize(i + 1);
    }
    if (priority_state[i].first != nullptr) {
      cluster_rebuilt |= parent_.updateHostsPerLocality(
          i, weighted_priority_health, overprovisioning_factor, *priority_state[i].first,
          parent_.locality_weights_map_[i], priority_state[i].second, priority_state_manager,
          *all_hosts, all_new_hosts);
    } else {
      // If the new update contains a priority with no hosts, call the update function with an empty
      // set of hosts.
      cluster_rebuilt |=
          parent_.updateHostsPerLocality(i, weighted_priority_health, overprovisioning_factor, {},
                                         parent_.locality_weights_map_[i], empty_locality_map,
                                         priority_state_manager, *all_hosts, all_new_hosts);
    }
  }

  // Loop over all priorities not present in the config that already exists. This will
  // empty out any remaining priority that the config update did not refer to.
  for (size_t i = priority_state.size(); i < parent_.priority_set_.hostSetsPerPriority().size();
       ++i) {
    if (parent_.locality_weights_map_.size() <= i) {
      parent_.locality_weights_map_.resize(i + 1);
    }
    cluster_rebuilt |= parent_.updateHostsPerLocality(
        i, weighted_priority_health, overprovisioning_factor, {}, parent_.locality_weights_map_[i],
        empty_locality_map, priority_state_manager, *all_hosts, all_new_hosts);
  }

  if (!cluster_rebuilt) {
    parent_.info_->configUpdateStats().update_no_rebuild_.inc();
  }

  // If we didn't setup to initialize when our first round of health checking is complete, just
  // do it now.
  parent_.onPreInitComplete();
}

void EdsClusterImpl::BatchUpdateHelper::updateLocalityEndpoints(
    const envoy::config::endpoint::v3::LbEndpoint& lb_endpoint,
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint,
    PriorityStateManager& priority_state_manager, absl::flat_hash_set<std::string>& all_new_hosts,
    const HostLookupMap* existing_hosts) {
  const auto address =
      THROW_OR_RETURN_VALUE(parent_.resolveProtoAddress(lb_endpoint.endpoint().address()),
                            const Network::Address::InstanceConstSharedPtr);
  std::vector<Network::Address::InstanceConstSharedPtr> address_list;
  if (!lb_endpoint.endpoint().additional_addresses().empty()) {
    address_list.push_back(address);
    for (const auto& additional_address : lb_endpoint.endpoint().additional_addresses()) {
      Network::Address::InstanceConstSharedPtr address =
          returnOrThrow(parent_.resolveProtoAddress(additional_address.address()));
      address_list.emplace_back(address);
    }
    if (!Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.happy_eyeballs_sort_non_ip_addresses")) {
      for (const Network::Address::InstanceConstSharedPtr& address : address_list) {
        // All addresses must by IP addresses.
        if (!address->ip()) {
          throwEnvoyExceptionOrPanic("additional_addresses must be IP addresses.");
        }
      }
    }
  }

  // When the configuration contains duplicate hosts, only the first one will be retained.
  const auto address_as_string = address->asString();
  if (all_new_hosts.contains(address_as_string)) {
    return;
  }

  if (existing_hosts != nullptr) {
    HostSharedPtr existing_host = existing_hosts->findHost(address_as_string);
    if (existing_host != nullptr &&
        EdsClusterImpl::endpointMatchesHost(lb_endpoint, locality_lb_endpoint, *address,
                                            *existing_host, parent_.constMetadataSharedPool())) {
      priority_state_manager.registerHostForPriority(existing_host, locality_lb_endpoint);
      all_new_hosts.emplace(address_as_string);
      return;
    }
  }

  priority_state_manager.registerHostForPriority(lb_endpoint.endpoint().hostname(), address,
                                                 address_list, locality_lb_endpoint, lb_endpoint);
  all_new_hosts.emplace(address_as_string);
}

bool EdsClusterImpl::endpointMatchesHost(
    const envoy::config::endpoint::v3::LbEndpoint& lb_endpoint,
    const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint,
    const Network::Address::Instance& address, const Host& host,
    Config::ConstMetadataSharedPoolSharedPtr metadata_pool) {
  const auto& endpoint = lb_endpoint.endpoint();
  // The host map is keyed by the address string, which omits the network namespace.
  // Endpoints with a health check config or additional addresses always get a new host, so the
  // health check address, health check hostname and address list are those of a default host.
  if (*host.address() != address || endpoint.has_health_check_config() ||
      !endpoint.additional_addresses().empty() || host.addressListOrNull() != nullptr ||
      host.healthCheckAddress() != host.address() || !host.hostnameForHealthChecks().empty() ||
      host.disableActiveHealthCheck()) {
    return false;
  }
  // Locality metadata is not compared: updateDynamicHostList() keeps the existing host when only
  // locality metadata changes, so reusing it gives the same result.
  const absl::string_view observability_name =
      endpoint.observability_name().empty() ? address.asStringView()
                                            : absl::string_view(endpoint.observability_name());
  return host.hostname() == endpoint.hostname() && host.observabilityName() == observability_name &&
         host.weight() == std::max(1U, lb_endpoint.load_balancing_weight().value()) &&
         host.priority() == locality_lb_endpoint.priority() &&
         host.edsHealthStatus() == lb_endpoint.health_status() &&
         LocalityEqualTo()(host.locality(), locality_lb_endpoint.locality()) &&
         // Hosts built from the pool share one metadata object per distinct content.
         host.metadata() == (lb_endpoint.has_metadata()
                                 ? metadata_pool->getObject(lb_endpoint.metadata())
                                 : nullptr);
}

absl::Status
EdsClusterImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& resources,
                               const std::string&) {
  if (resources.empty()) {
    ENVOY_LOG(debug, "Missing ClusterLoadAssignment for {} in onConfigUpdate()", edsServiceName());
    info_->configUpdateStats().update_empty_.inc();
    onPreInitComplete();
    return absl::OkStatus();
  }
  if (resources.size() != 1) {
    const auto msg = fmt::format("Unexpected EDS resource length: {}", resources.size());
    ENVOY_LOG(warn, "eds: cluster '{}' config rejected: {}", edsServiceName(), msg);
    return absl::InvalidArgumentError(msg);
  }

  const auto& cluster_load_assignment =
      Envoy::Protobuf::DynamicCastMessage<envoy::config::endpoint::v3::ClusterLoadAssignment>(
          resources[0].get().resource());
  if (cluster_load_assignment.cluster_name() != edsServiceName()) {
    const auto msg = fmt::format("Unexpected EDS cluster (expecting {}): {}", edsServiceName(),
                                 cluster_load_assignment.cluster_name());
    ENVOY_LOG(warn, "eds: cluster '{}' config rejected: {}", edsServiceName(), msg);
    return absl::InvalidArgumentError(msg);
  }
  // Validate that each locality doesn't have both LEDS and endpoints defined.
  // TODO(adisuissa): This is only needed for the API v3 support. In future major versions
  // the oneof definition will take care of it.
  for (const auto& locality : cluster_load_assignment.endpoints()) {
    if (locality.has_leds_cluster_locality_config() && locality.lb_endpoints_size() > 0) {
      const auto msg = fmt::format(
          "A ClusterLoadAssignment for cluster {} cannot include both LEDS (resource: {}) and a "
          "list of endpoints.",
          edsServiceName(), locality.leds_cluster_locality_config().leds_collection_name());
      ENVOY_LOG(warn, "eds: cluster '{}' config rejected: {}", edsServiceName(), msg);
      return absl::InvalidArgumentError(msg);
    }
  }

  // Disable timer (if enabled) as we have received new assignment.
  if (assignment_timeout_->enabled()) {
    assignment_timeout_->disableTimer();
    if (eds_resources_cache_.has_value()) {
      eds_resources_cache_->disableExpiryTimer(edsServiceName());
    }
  }
  // Check if endpoint_stale_after is set.
  const uint64_t stale_after_ms =
      PROTOBUF_GET_MS_OR_DEFAULT(cluster_load_assignment.policy(), endpoint_stale_after, 0);
  if (stale_after_ms > 0) {
    // Stat to track how often we receive valid assignment_timeout in response.
    info_->configUpdateStats().assignment_timeout_received_.inc();
    assignment_timeout_->enableTimer(std::chrono::milliseconds(stale_after_ms));
    if (eds_resources_cache_.has_value()) {
      eds_resources_cache_->setExpiryTimer(edsServiceName(),
                                           std::chrono::milliseconds(stale_after_ms));
    }
  }

  update(cluster_load_assignment);
  // If previously used a cached version, remove the subscription from the cache's
  // callbacks.
  if (using_cached_resource_) {
    eds_resources_cache_->removeCallback(edsServiceName(), this);
    using_cached_resource_ = false;
  }
  return absl::OkStatus();
}

void EdsClusterImpl::update(
    const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment) {
  // Drop overload configuration parsing.
  THROW_IF_NOT_OK(parseDropOverloadConfig(cluster_load_assignment));

  // Compare the current set of LEDS localities (localities using LEDS) to the one received in the
  // update. A LEDS locality can either be added, removed, or kept. If it is added we add a
  // subscription to it, and if it is removed we delete the subscription.
  LedsConfigSet cla_leds_configs;

  for (const auto& locality : cluster_load_assignment.endpoints()) {
    if (locality.has_leds_cluster_locality_config()) {
      cla_leds_configs.emplace(locality.leds_cluster_locality_config());
    }
  }

  // Remove the LEDS localities that are not needed anymore.
  absl::erase_if(leds_localities_, [&cla_leds_configs](const auto& item) {
    auto const& [leds_config, _] = item;
    // Returns true if the leds_config isn't in the cla_leds_configs
    return cla_leds_configs.find(leds_config) == cla_leds_configs.end();
  });

  const envoy::config::endpoint::v3::ClusterLoadAssignment* used_load_assignment;
  if (!cla_leds_configs.empty() || eds_resources_cache_.has_value()) {
    cluster_load_assignment_ =
        ArenaWrappedProto<envoy::config::endpoint::v3::ClusterLoadAssignment>(
            cluster_load_assignment);
    used_load_assignment = cluster_load_assignment_.get();
  } else {
    cluster_load_assignment_ = nullptr;
    used_load_assignment = &cluster_load_assignment;
  }

  // Add all the LEDS localities that are new.
  for (const auto& leds_config : cla_leds_configs) {
    if (leds_localities_.find(leds_config) == leds_localities_.end()) {
      ENVOY_LOG(trace, "Found new LEDS config in EDS onConfigUpdate() for cluster {}: {}",
                edsServiceName(), leds_config.DebugString());

      // Create a new LEDS subscription and add it to the subscriptions map.
      LedsSubscriptionPtr leds_locality_subscription = std::make_unique<LedsSubscription>(
          leds_config, edsServiceName(), *transport_factory_context_, info_->statsScope(),
          [this]() {
            if (validateAllLedsUpdated()) {
              ASSERT(cluster_load_assignment_ != nullptr);
              BatchUpdateHelper helper(*this, *cluster_load_assignment_);
              priority_set_.batchHostUpdate(helper);
            }
          });
      leds_localities_.emplace(leds_config, std::move(leds_locality_subscription));
    }
  }

  // If all the LEDS localities are updated, the EDS update can occur. If not, then when the last
  // LEDS locality will be updated, it will trigger the EDS update helper.
  if (!validateAllLedsUpdated()) {
    return;
  }

  BatchUpdateHelper helper(*this, *used_load_assignment);
  priority_set_.batchHostUpdate(helper);
}

absl::Status
EdsClusterImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& added_resources,
                               const Protobuf::RepeatedPtrField<std::string>&, const std::string&) {
  return onConfigUpdate(added_resources, "");
}

void EdsClusterImpl::onAssignmentTimeout() {
  // We can no longer use the assignments, remove them.
  // TODO(vishalpowar) This is not going to work for incremental updates, and we
  // need to instead change the health status to indicate the assignments are
  // stale.
  // TODO(snowp): This should probably just use xDS TTLs?
  envoy::config::endpoint::v3::ClusterLoadAssignment resource;
  resource.set_cluster_name(edsServiceName());
  update(std::move(resource));

  if (eds_resources_cache_.has_value()) {
    // Clear the resource so it won't be used, and its watchers will be notified.
    eds_resources_cache_->removeResource(edsServiceName());
  }
  // Stat to track how often we end up with stale assignments.
  info_->configUpdateStats().assignment_stale_.inc();
}

void EdsClusterImpl::onCachedResourceRemoved(absl::string_view resource_name) {
  ASSERT(resource_name == edsServiceName());
  // Disable the timer if previously started.
  if (assignment_timeout_->enabled()) {
    assignment_timeout_->disableTimer();
    eds_resources_cache_->disableExpiryTimer(edsServiceName());
  }
  envoy::config::endpoint::v3::ClusterLoadAssignment resource;
  resource.set_cluster_name(edsServiceName());
  update(std::move(resource));
}

void EdsClusterImpl::reloadHealthyHostsHelper(const HostSharedPtr& host) {
  if (info()->gracefulHostRemoval()) {
    reloadHealthyHostsWithGracefulHostRemoval(/*remove_hosts=*/false, host);
    return;
  }

  // Here we will see if we have a host that has been marked for deletion by service discovery
  // but has been stabilized due to passing active health checking. If such a host is now
  // failing active health checking we can remove it during this health check update.
  HostSharedPtr host_to_exclude = host;
  if (host_to_exclude != nullptr &&
      host_to_exclude->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC) &&
      host_to_exclude->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
    // Empty for clarity.
  } else {
    // Do not exclude and remove the host during the update.
    host_to_exclude = nullptr;
  }

  const auto& host_sets = prioritySet().hostSetsPerPriority();
  for (size_t priority = 0; priority < host_sets.size(); ++priority) {
    const auto& host_set = host_sets[priority];

    // Filter current hosts in case we need to exclude a host.
    HostVectorSharedPtr hosts_copy(new HostVector());
    std::copy_if(host_set->hosts().begin(), host_set->hosts().end(),
                 std::back_inserter(*hosts_copy),
                 [&host_to_exclude](const HostSharedPtr& host) { return host_to_exclude != host; });

    // Setup a hosts to remove vector in case we need to exclude a host.
    HostVector hosts_to_remove;
    if (hosts_copy->size() != host_set->hosts().size()) {
      ASSERT(hosts_copy->size() == host_set->hosts().size() - 1);
      hosts_to_remove.emplace_back(host_to_exclude);
    }

    // Filter hosts per locality in case we need to exclude a host.
    HostsPerLocalityConstSharedPtr hosts_per_locality_copy = host_set->hostsPerLocality().filter(
        {[&host_to_exclude](const Host& host) { return &host != host_to_exclude.get(); }})[0];

    prioritySet().updateHosts(
        priority, HostSetImpl::partitionHosts(hosts_copy, hosts_per_locality_copy),
        host_set->localityWeights(), {}, hosts_to_remove, std::nullopt, std::nullopt);
  }
}

void EdsClusterImpl::reloadHealthyHostsWithGracefulHostRemoval(const bool remove_hosts,
                                                               const HostSharedPtr& changed_host) {
  // The priorities must not be updated while a batch update is active (e.g. from the member update
  // callbacks run at the end of a batch update), as a batch update must cover all the updates of
  // its priorities. The healthy hosts are reloaded on a later event loop iteration instead.
  if (prioritySet().batchUpdateActive()) {
    graceful_host_removal_reload_pending_ = true;
    scheduleGracefulHostRemoval();
    return;
  }
  const bool reload_pending = std::exchange(graceful_host_removal_reload_pending_, false);

  // Hosts retained with PENDING_DYNAMIC_REMOVAL in a priority are kept while at least one host in
  // that priority is still warming up and the priority has not yet reached the healthy panic
  // threshold (or, for priorities without warming hosts of their own, while another priority in
  // the cluster is warming up and no priority in the cluster has reached the healthy panic
  // threshold), and are removed once the threshold is met, warming ends, or they are no longer
  // healthy. When locality-weighted load balancing is active for a priority, hosts in localities
  // with a zero weight are excluded from the threshold evaluation, since locality-weighted load
  // balancing does not route traffic to them.
  const auto& host_sets = prioritySet().hostSetsPerPriority();
  const LocalityWeightsMap no_locality_weights;
  const auto configured_locality_weights = [&](size_t priority) -> const LocalityWeightsMap& {
    return priority < locality_weights_map_.size() ? locality_weights_map_[priority]
                                                   : no_locality_weights;
  };
  const bool cluster_locality_weighted = info_->lbConfig().has_locality_weighted_lb_config();
  std::vector<PriorityWarmupState> warmup_state;
  bool cluster_has_warming_host = false;
  bool cluster_meets_panic_threshold = false;
  bool has_hosts_to_remove = false;
  const auto should_remove_host_in_priority = [&](size_t priority, const Host& host) {
    if (!host.healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
      return false;
    }
    const bool retain_in_priority = health_checker_ != nullptr &&
                                    ((warmup_state[priority].has_warming_host &&
                                      !warmup_state[priority].meets_panic_threshold) ||
                                     (cluster_has_warming_host && !cluster_meets_panic_threshold));
    return !retain_in_priority || !canRetainHost(host);
  };
  if (has_retained_hosts_) {
    const uint64_t panic_threshold_percent = healthyPanicThresholdPercent();
    warmup_state.resize(host_sets.size());
    for (size_t priority = 0; priority < host_sets.size(); ++priority) {
      const LocalityWeightsMap& locality_weights = configured_locality_weights(priority);
      const bool locality_weighted =
          cluster_locality_weighted || hasPositiveLocalityWeight(locality_weights);
      warmup_state[priority] =
          evaluatePriorityWarmupState(host_sets[priority]->hosts(), locality_weights,
                                      locality_weighted, panic_threshold_percent);
      cluster_has_warming_host =
          cluster_has_warming_host || warmup_state[priority].has_warming_host;
      cluster_meets_panic_threshold =
          cluster_meets_panic_threshold || warmup_state[priority].meets_panic_threshold;
    }
    for (size_t priority = 0; priority < host_sets.size() && !has_hosts_to_remove; ++priority) {
      const auto& hosts = host_sets[priority]->hosts();
      has_hosts_to_remove = std::any_of(hosts.begin(), hosts.end(), [&](const HostSharedPtr& host) {
        return should_remove_host_in_priority(priority, *host);
      });
    }
  }

  if (remove_hosts && !has_hosts_to_remove && !reload_pending) {
    // The removal of the retained hosts was scheduled, but they are not to be removed anymore
    // (e.g. since an update removed or added them back in the meantime). The healthy hosts were
    // already reloaded when the removal was scheduled, and by every update since.
    return;
  }

  if (!remove_hosts || !has_hosts_to_remove) {
    // Hosts are not removed when the healthy hosts are reloaded from the callbacks of the health
    // checker or of the outlier detector, since removing hosts updates both of them. They are
    // removed on a later event loop iteration instead, after the healthy hosts are updated here.
    if (has_hosts_to_remove) {
      scheduleGracefulHostRemoval();
    }
    const auto reload_priority = [&](size_t priority) {
      const auto& host_set = host_sets[priority];
      prioritySet().updateHosts(
          priority,
          HostSetImpl::partitionHosts(host_set->hostsPtr(), host_set->hostsPerLocalityPtr()),
          host_set->localityWeights(), {}, {}, std::nullopt, std::nullopt);
    };
    // As in ClusterImplBase::reloadHealthyHostsHelper(), a health change only reloads the priority
    // of the host, since the healthy hosts of a priority only depend on the hosts of that priority.
    // If an earlier reload was deferred during a batch update, reload all priorities since the
    // deferred reload may have applied to any priority.
    if (!reload_pending && changed_host != nullptr && changed_host->priority() < host_sets.size() &&
        Runtime::runtimeFeatureEnabled("envoy.reloadable_features.incremental_health_transition")) {
      reload_priority(changed_host->priority());
      return;
    }
    for (size_t priority = 0; priority < host_sets.size(); ++priority) {
      reload_priority(priority);
    }
    return;
  }

  // Remove the hosts from all the priorities in a single batch update.
  struct PriorityUpdate {
    uint32_t priority;
    PrioritySet::UpdateHostsParams update_hosts_params;
    LocalityWeightsConstSharedPtr locality_weights;
    HostVector hosts_removed;
  };
  std::vector<PriorityUpdate> updates;
  updates.reserve(host_sets.size());
  uint64_t max_host_weight = 1;
  bool remaining_retained_hosts = false;
  for (uint32_t priority = 0; priority < host_sets.size(); ++priority) {
    const auto& host_set = host_sets[priority];
    auto hosts = std::make_shared<HostVector>();
    HostVector hosts_removed;
    for (const HostSharedPtr& host : host_set->hosts()) {
      if (should_remove_host_in_priority(priority, *host)) {
        hosts_removed.push_back(host);
        continue;
      }
      if (host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
        remaining_retained_hosts = true;
      }
      hosts->push_back(host);
      max_host_weight = std::max<uint64_t>(max_host_weight, host->weight());
    }
    if (hosts_removed.empty() && !reload_pending) {
      continue;
    }
    HostsPerLocalityConstSharedPtr hosts_per_locality = host_set->hostsPerLocalityPtr();
    LocalityWeightsConstSharedPtr locality_weights = host_set->localityWeights();
    if (!hosts_removed.empty()) {
      ENVOY_LOG(debug, "removing {} retained hosts from priority {} of cluster {}",
                hosts_removed.size(), priority, info_->name());
      hosts_per_locality = hosts_per_locality->filter(
          {[&](const Host& host) { return !should_remove_host_in_priority(priority, host); }})[0];
      // Also remove the localities left without any host, along with their weights, so that the
      // localities of the priority are the same as if it was rebuilt from the configuration.
      const auto& buckets = hosts_per_locality->get();
      if (std::any_of(buckets.begin(), buckets.end(),
                      [](const HostVector& bucket) { return bucket.empty(); }) &&
          (locality_weights == nullptr || locality_weights->size() == buckets.size())) {
        std::vector<HostVector> non_empty_buckets;
        non_empty_buckets.reserve(buckets.size());
        bool has_local_locality = false;
        for (size_t i = 0; i < buckets.size(); ++i) {
          if (buckets[i].empty()) {
            continue;
          }
          if (i == 0 && hosts_per_locality->hasLocalLocality()) {
            has_local_locality = true;
          }
          non_empty_buckets.push_back(buckets[i]);
        }
        hosts_per_locality = std::make_shared<HostsPerLocalityImpl>(std::move(non_empty_buckets),
                                                                    has_local_locality);
      }
    }
    if (locality_weights != nullptr && priority < locality_weights_map_.size() &&
        priority < retained_locality_weights_map_.size() &&
        (!hosts_removed.empty() || !retained_locality_weights_map_[priority].empty())) {
      retained_locality_weights_map_[priority] = retainedLocalityWeights(
          *hosts, locality_weights_map_[priority], {}, retained_locality_weights_map_[priority]);
      locality_weights =
          buildLocalityWeightsForBuckets(hosts_per_locality->get(), locality_weights_map_[priority],
                                         retained_locality_weights_map_[priority]);
    }
    updates.push_back({priority, HostSetImpl::partitionHosts(std::move(hosts), hosts_per_locality),
                       std::move(locality_weights), std::move(hosts_removed)});
  }
  has_retained_hosts_ = remaining_retained_hosts;
  info_->endpointStats().max_host_weight_.set(max_host_weight);

  // Update the priorities with healthy (and then degraded) hosts first, so that removing hosts
  // never leaves the cluster transiently without usable hosts.
  const auto has_reachable_hosts = [&](const HostVector& eligible_hosts,
                                       const HostsPerLocality& eligible_hosts_per_locality,
                                       const LocalityWeightsConstSharedPtr& locality_weights) {
    if (eligible_hosts.empty()) {
      return false;
    }
    const bool has_positive_weight = locality_weights != nullptr &&
                                     std::any_of(locality_weights->begin(), locality_weights->end(),
                                                 [](uint32_t weight) { return weight != 0; });
    if (!cluster_locality_weighted && !has_positive_weight) {
      return true;
    }
    if (locality_weights == nullptr) {
      return false;
    }
    const auto& buckets = eligible_hosts_per_locality.get();
    for (size_t i = 0; i < buckets.size() && i < locality_weights->size(); ++i) {
      if ((*locality_weights)[i] != 0 && !buckets[i].empty()) {
        return true;
      }
    }
    return false;
  };
  auto non_healthy_begin =
      std::stable_partition(updates.begin(), updates.end(), [&](const PriorityUpdate& update) {
        return has_reachable_hosts(update.update_hosts_params.healthy_hosts->get(),
                                   *update.update_hosts_params.healthy_hosts_per_locality,
                                   update.locality_weights);
      });
  std::stable_partition(non_healthy_begin, updates.end(), [&](const PriorityUpdate& update) {
    return has_reachable_hosts(update.update_hosts_params.degraded_hosts->get(),
                               *update.update_hosts_params.degraded_hosts_per_locality,
                               update.locality_weights) ||
           update.hosts_removed.empty();
  });

  class RemoveHostsBatchUpdate : public PrioritySet::BatchUpdateCb {
  public:
    explicit RemoveHostsBatchUpdate(std::vector<PriorityUpdate>& updates) : updates_(updates) {}

    // PrioritySet::BatchUpdateCb
    void batchUpdate(PrioritySet::HostUpdateCb& host_update_cb) override {
      for (PriorityUpdate& update : updates_) {
        host_update_cb.updateHosts(update.priority, std::move(update.update_hosts_params),
                                   std::move(update.locality_weights), {}, update.hosts_removed,
                                   std::nullopt, std::nullopt);
      }
    }

  private:
    std::vector<PriorityUpdate>& updates_;
  };
  RemoveHostsBatchUpdate batch_update(updates);
  prioritySet().batchHostUpdate(batch_update);
}

void EdsClusterImpl::scheduleGracefulHostRemoval() {
  if (graceful_host_removal_timer_ == nullptr) {
    graceful_host_removal_timer_ = main_thread_dispatcher_.createTimer(
        [this]() -> void { reloadHealthyHostsWithGracefulHostRemoval(/*remove_hosts=*/true); });
  }
  if (!graceful_host_removal_timer_->enabled()) {
    graceful_host_removal_timer_->enableTimer(std::chrono::milliseconds(0));
  }
}

uint64_t EdsClusterImpl::healthyPanicThresholdPercent() const {
  return std::min<uint64_t>(100, runtime_.snapshot().getInteger("upstream.healthy_panic_threshold",
                                                                default_healthy_panic_percent_));
}

bool EdsClusterImpl::updateHostsPerLocality(
    const uint32_t priority, bool weighted_priority_health, const uint32_t overprovisioning_factor,
    const HostVector& new_hosts, LocalityWeightsMap& locality_weights_map,
    LocalityWeightsMap& new_locality_weights_map, PriorityStateManager& priority_state_manager,
    const HostLookupMap& all_hosts, const absl::flat_hash_set<std::string>& all_new_hosts) {
  const auto& host_set = priority_set_.getOrCreateHostSet(priority, overprovisioning_factor);
  HostVectorSharedPtr current_hosts_copy(new HostVector(host_set.hosts()));

  HostVector hosts_added;
  HostVector hosts_removed;
  hosts_added.reserve(new_hosts.size());
  hosts_removed.reserve(host_set.hosts().size());
  // We need to trigger updateHosts with the new host vectors if they have changed. We also do this
  // when the locality weight map or the overprovisioning factor. Note calling updateDynamicHostList
  // is responsible for both determining whether there was a change and to perform the actual update
  // to current_hosts_copy, so it must be called even if we know that we need to update (e.g. if the
  // overprovisioning factor changes).
  //
  // TODO(htuch): We eagerly update all the host sets here on weight changes, which may have
  // performance implications, since this has the knock on effect that we rebuild the load balancers
  // and locality scheduler. See the comment in BaseDynamicClusterImpl::updateDynamicHostList
  // about this. In the future we may need to do better here.
  const bool hosts_updated = updateDynamicHostList(
      new_hosts, *current_hosts_copy, hosts_added, hosts_removed,
      [&all_hosts](const std::string& address) { return all_hosts.findHost(address); },
      all_new_hosts);
  if (hosts_updated || host_set.weightedPriorityHealth() != weighted_priority_health ||
      host_set.overprovisioningFactor() != overprovisioning_factor ||
      locality_weights_map != new_locality_weights_map) {
    ASSERT(std::all_of(current_hosts_copy->begin(), current_hosts_copy->end(),
                       [&](const auto& host) { return host->priority() == priority; }));
    locality_weights_map = new_locality_weights_map;
    ENVOY_LOG(debug,
              "EDS hosts or locality weights changed for cluster: {} current hosts {} priority {}",
              info_->name(), host_set.hosts().size(), host_set.priority());

    priority_state_manager.updateClusterPrioritySet(
        priority, std::move(current_hosts_copy), hosts_added, hosts_removed, std::nullopt,
        weighted_priority_health, overprovisioning_factor);
    return true;
  }
  return false;
}

bool EdsClusterImpl::updatePrioritiesWithGracefulHostRemoval(
    const bool weighted_priority_health, const uint32_t overprovisioning_factor,
    PriorityStateManager& priority_state_manager, const HostLookupMap& all_hosts,
    const absl::flat_hash_set<std::string>& all_new_hosts) {
  // graceful_host_removal implies ignore_health_on_host_removal, so the hosts are first reconciled
  // with the configuration without retaining any host, and the removed hosts are retained below.
  ASSERT(info_->drainConnectionsOnHostRemoval());
  auto& priority_state = priority_state_manager.priorityState();
  // The existing priorities that are not present in the configuration are emptied out as
  // priorities without hosts.
  if (priority_state.size() < priority_set_.hostSetsPerPriority().size()) {
    priority_state.resize(priority_set_.hostSetsPerPriority().size());
  }
  if (locality_weights_map_.size() < priority_state.size()) {
    locality_weights_map_.resize(priority_state.size());
  }
  if (retained_locality_weights_map_.size() < priority_state.size()) {
    retained_locality_weights_map_.resize(priority_state.size());
  }

  struct PriorityUpdate {
    const HostSet* host_set{};
    HostVectorSharedPtr hosts;
    HostVector hosts_added;
    HostVector hosts_removed;
    bool hosts_updated{};
    // Whether the priority had hosts retained with PENDING_DYNAMIC_REMOVAL before the update.
    bool had_retained_hosts{};
    // Number of removed hosts retained with PENDING_DYNAMIC_REMOVAL in this update.
    size_t retained_count{};
    PriorityWarmupState warmup_state;
    // Whether the priority has healthy or degraded serving hosts after retention.
    bool has_healthy_host{};
    bool has_degraded_host{};
    LocalityWeightsMap new_retained_weights;
    LocalityWeightsMap effective_locality_weights;
  };
  std::vector<PriorityUpdate> updates(priority_state.size());
  const HostVector no_hosts;
  const bool cluster_locality_weighted = info_->lbConfig().has_locality_weighted_lb_config();
  const uint64_t panic_threshold_percent = healthyPanicThresholdPercent();
  bool cluster_has_warming_host = false;
  bool cluster_meets_panic_threshold = false;
  size_t remaining_cluster_deficit = 0;
  for (uint32_t priority = 0; priority < updates.size(); ++priority) {
    PriorityUpdate& update = updates[priority];
    // The host sets of new priorities are not created here, but by updateClusterPrioritySet() below
    // (with the updated configuration), so that their creation is notified to the callbacks of the
    // priority set.
    const auto& host_sets = priority_set_.hostSetsPerPriority();
    update.host_set = priority < host_sets.size() ? host_sets[priority].get() : nullptr;
    const HostVector& current_hosts =
        update.host_set != nullptr ? update.host_set->hosts() : no_hosts;
    update.had_retained_hosts =
        std::any_of(current_hosts.begin(), current_hosts.end(), [](const HostSharedPtr& host) {
          return host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
        });
    const HostVector& new_hosts =
        priority_state[priority].first != nullptr ? *priority_state[priority].first : no_hosts;
    update.hosts = std::make_shared<HostVector>(current_hosts);
    update.hosts_added.reserve(new_hosts.size());
    update.hosts_removed.reserve(current_hosts.size());
    update.hosts_updated = updateDynamicHostList(
        new_hosts, *update.hosts, update.hosts_added, update.hosts_removed,
        [&all_hosts](const std::string& address) { return all_hosts.findHost(address); },
        all_new_hosts);
    // When locality-weighted load balancing is active for the priority, hosts in localities with a
    // zero weight are excluded from the threshold evaluation, since locality-weighted load
    // balancing does not route traffic to them.
    const LocalityWeightsMap& configured_locality_weights = priority_state[priority].second;
    const bool locality_weighted =
        cluster_locality_weighted || hasPositiveLocalityWeight(configured_locality_weights);
    update.warmup_state = evaluatePriorityWarmupState(*update.hosts, configured_locality_weights,
                                                      locality_weighted, panic_threshold_percent);
    cluster_has_warming_host = cluster_has_warming_host || update.warmup_state.has_warming_host;
    cluster_meets_panic_threshold =
        cluster_meets_panic_threshold || update.warmup_state.meets_panic_threshold;
    remaining_cluster_deficit += update.warmup_state.max_retained_hosts;
  }

  // Retain healthy removed hosts with PENDING_DYNAMIC_REMOVAL in any priority that has warming
  // hosts in the updated configuration and has not yet reached the healthy panic threshold, capped
  // at max_retained_hosts per priority to bound retained state under EDS churn. When no priority
  // in the cluster has reached the healthy panic threshold, any unused portion of the cluster-wide
  // warming deficit is shared across priorities in priority order so priorities without warming
  // hosts of their own (or warming priorities with extra removed hosts) can preserve capacity while
  // other priorities warm up. Removed hosts whose address is still in the configuration either
  // moved to another priority or are replaced by a new host (e.g. because their health check
  // configuration, hostname or locality changed): they are removed as with
  // ignore_health_on_host_removal.
  if (health_checker_ != nullptr && cluster_has_warming_host && remaining_cluster_deficit > 0) {
    struct RetentionCandidates {
      HostVector fresh;
      size_t fresh_offset{};
      HostVector previously_retained;
      size_t previously_retained_offset{};
      HostVector non_retainable;
      bool partitioned{};
    };
    std::vector<RetentionCandidates> candidates(updates.size());
    const auto retain_host = [&](uint32_t priority, const HostSharedPtr& host) {
      host->healthFlagSet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL);
      updates[priority].hosts->push_back(host);
      ++updates[priority].retained_count;
    };
    const auto retain_up_to = [&](uint32_t priority, HostVector& pool, size_t& offset,
                                  size_t limit) -> size_t {
      size_t retained = 0;
      while (offset < pool.size() && retained < limit) {
        retain_host(priority, pool[offset++]);
        ++retained;
      }
      return retained;
    };

    // Pass 1: partition candidates and satisfy each own-warming priority up to its per-priority
    // cap, preferring freshly removed healthy hosts over previously retained hosts.
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      PriorityUpdate& update = updates[priority];
      const size_t max_retained = update.warmup_state.max_retained_hosts;
      if (max_retained == 0 && cluster_meets_panic_threshold) {
        continue;
      }
      RetentionCandidates& entry = candidates[priority];
      entry.partitioned = true;
      const LocalityWeightsMap& configured_locality_weights = priority_state[priority].second;
      const LocalityWeightsMap& previous_configured_weights = locality_weights_map_[priority];
      const LocalityWeightsMap& previous_retained_weights =
          retained_locality_weights_map_[priority];
      const bool was_locality_weighted = cluster_locality_weighted ||
                                         hasPositiveLocalityWeight(previous_configured_weights) ||
                                         hasPositiveLocalityWeight(previous_retained_weights);
      for (const HostSharedPtr& host : update.hosts_removed) {
        const bool routable_if_retained =
            !was_locality_weighted ||
            isHostInRoutableLocality(*host, configured_locality_weights, true) ||
            isHostInRoutableLocality(*host, previous_configured_weights, true) ||
            isHostInRoutableLocality(*host, previous_retained_weights, true);
        if (!all_new_hosts.contains(host->address()->asString()) && canRetainHost(*host) &&
            routable_if_retained) {
          if (host->healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
            entry.previously_retained.push_back(host);
          } else {
            entry.fresh.push_back(host);
          }
        } else {
          entry.non_retainable.push_back(host);
        }
      }
      if (max_retained > 0) {
        size_t retained = retain_up_to(priority, entry.fresh, entry.fresh_offset, max_retained);
        retained += retain_up_to(priority, entry.previously_retained,
                                 entry.previously_retained_offset, max_retained - retained);
        ASSERT(retained <= remaining_cluster_deficit);
        remaining_cluster_deficit -= retained;
      }
    }

    // Pass 2: when no priority in the cluster meets the healthy panic threshold, allocate any
    // remaining cluster-wide warming deficit across priorities in priority order, preferring
    // freshly removed healthy hosts over previously retained hosts.
    if (!cluster_meets_panic_threshold && remaining_cluster_deficit > 0) {
      for (uint32_t priority = 0; priority < updates.size() && remaining_cluster_deficit > 0;
           ++priority) {
        RetentionCandidates& entry = candidates[priority];
        if (!entry.partitioned) {
          continue;
        }
        remaining_cluster_deficit -=
            retain_up_to(priority, entry.fresh, entry.fresh_offset, remaining_cluster_deficit);
      }
      for (uint32_t priority = 0; priority < updates.size() && remaining_cluster_deficit > 0;
           ++priority) {
        RetentionCandidates& entry = candidates[priority];
        if (!entry.partitioned) {
          continue;
        }
        remaining_cluster_deficit -=
            retain_up_to(priority, entry.previously_retained, entry.previously_retained_offset,
                         remaining_cluster_deficit);
      }
    }

    // Finalize hosts_removed with all ineligible and remaining candidate hosts.
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      RetentionCandidates& entry = candidates[priority];
      if (!entry.partitioned) {
        continue;
      }
      for (size_t i = entry.fresh_offset; i < entry.fresh.size(); ++i) {
        entry.non_retainable.push_back(std::move(entry.fresh[i]));
      }
      for (size_t i = entry.previously_retained_offset; i < entry.previously_retained.size(); ++i) {
        entry.non_retainable.push_back(std::move(entry.previously_retained[i]));
      }
      if (updates[priority].retained_count > 0) {
        ENVOY_LOG(debug,
                  "EDS retaining {} removed hosts in priority {} of cluster {} during warmup",
                  updates[priority].retained_count, priority, info_->name());
      }
      updates[priority].hosts_removed = std::move(entry.non_retainable);
    }
  }

  bool has_usable_priority = false;
  uint64_t max_host_weight = 1;
  for (uint32_t priority = 0; priority < updates.size(); ++priority) {
    PriorityUpdate& update = updates[priority];
    const LocalityWeightsMap& configured_locality_weights = priority_state[priority].second;
    update.new_retained_weights = retainedLocalityWeights(
        *update.hosts, configured_locality_weights, locality_weights_map_[priority],
        retained_locality_weights_map_[priority]);
    update.effective_locality_weights = configured_locality_weights;
    for (const auto& [locality, weight] : update.new_retained_weights) {
      update.effective_locality_weights[locality] = weight;
    }
    if (!update.new_retained_weights.empty()) {
      scaleLocalityWeightsIfNeeded(update.effective_locality_weights);
    }
    const bool locality_weighted =
        cluster_locality_weighted || hasPositiveLocalityWeight(update.effective_locality_weights);
    for (const HostSharedPtr& host : *update.hosts) {
      max_host_weight = std::max<uint64_t>(max_host_weight, host->weight());
      if (HostSetImpl::excludedByHealthFlags(*host) ||
          !isHostInRoutableLocality(*host, update.effective_locality_weights, locality_weighted)) {
        continue;
      }
      if (host->coarseHealth() == Host::Health::Healthy) {
        update.has_healthy_host = true;
        has_usable_priority = true;
      } else if (host->coarseHealth() == Host::Health::Degraded) {
        update.has_degraded_host = true;
        has_usable_priority = true;
      }
    }
  }
  // updateDynamicHostList() sets the maximum host weight of each priority in turn, without the
  // retained hosts: set it for all the hosts of the cluster instead.
  info_->endpointStats().max_host_weight_.set(max_host_weight);

  has_retained_hosts_ =
      std::any_of(updates.begin(), updates.end(),
                  [](const PriorityUpdate& update) { return update.retained_count > 0; });

  bool cluster_rebuilt = false;
  const auto update_priority = [&](const uint32_t priority) {
    PriorityUpdate& update = updates[priority];
    LocalityWeightsMap& locality_weights_map = locality_weights_map_[priority];
    LocalityWeightsMap& retained_locality_weights_map = retained_locality_weights_map_[priority];
    LocalityWeightsMap& new_locality_weights_map = priority_state[priority].second;
    // A priority that had retained hosts is always rebuilt, since its retained hosts may have been
    // removed, retained again or added back, which may change the weights of their localities. A
    // new priority is always created, even without hosts.
    if (update.host_set != nullptr && !update.hosts_updated && !update.had_retained_hosts &&
        retained_locality_weights_map.empty() && update.new_retained_weights.empty() &&
        update.host_set->weightedPriorityHealth() == weighted_priority_health &&
        update.host_set->overprovisioningFactor() == overprovisioning_factor &&
        locality_weights_map == new_locality_weights_map) {
      return;
    }
    ASSERT(std::all_of(update.hosts->begin(), update.hosts->end(),
                       [&](const auto& host) { return host->priority() == priority; }));
    locality_weights_map = new_locality_weights_map;
    retained_locality_weights_map = std::move(update.new_retained_weights);
    // The locality weights of the priority state are used by updateClusterPrioritySet().
    new_locality_weights_map = std::move(update.effective_locality_weights);
    ENVOY_LOG(
        debug, "EDS hosts or locality weights changed for cluster: {} current hosts {} priority {}",
        info_->name(), update.host_set != nullptr ? update.host_set->hosts().size() : 0, priority);

    priority_state_manager.updateClusterPrioritySet(
        priority, std::move(update.hosts), update.hosts_added, update.hosts_removed, std::nullopt,
        weighted_priority_health, overprovisioning_factor);
    cluster_rebuilt = true;
  };
  // Update priorities with healthy (and then degraded) hosts first so that removing hosts never
  // leaves the cluster transiently without usable hosts.
  if (has_usable_priority) {
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      if (updates[priority].has_healthy_host) {
        update_priority(priority);
      }
    }
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      if (!updates[priority].has_healthy_host && updates[priority].has_degraded_host) {
        update_priority(priority);
      }
    }
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      if (!updates[priority].has_healthy_host && !updates[priority].has_degraded_host) {
        update_priority(priority);
      }
    }
  } else {
    for (uint32_t priority = 0; priority < updates.size(); ++priority) {
      update_priority(priority);
    }
  }
  return cluster_rebuilt;
}

void EdsClusterImpl::onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                                          const EnvoyException*) {
  ASSERT(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure != reason);
  // Config failure may happen if Envoy times out waiting for the EDS resource.
  // If it is a timeout, the eds resources cache is enabled,
  // and there is a cached ClusterLoadAssignment, then the cached assignment should be used.
  if (reason == Envoy::Config::ConfigUpdateFailureReason::FetchTimedout &&
      eds_resources_cache_.has_value()) {
    ENVOY_LOG(trace, "onConfigUpdateFailed due to timeout for {}, looking for cached resources",
              edsServiceName());
    auto cached_resource = eds_resources_cache_->getResource(edsServiceName(), this);
    if (cached_resource.has_value()) {
      ENVOY_LOG(
          debug,
          "Did not receive EDS response on time, using cached ClusterLoadAssignment for cluster {}",
          edsServiceName());
      info_->configUpdateStats().assignment_use_cached_.inc();
      using_cached_resource_ = true;
      update(*cached_resource);
      return;
    }
  }
  // We need to allow server startup to continue, even if we have a bad config.
  onPreInitComplete();
}

absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
EdsClusterFactory::createClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                                     ClusterFactoryContext& context) {
  // TODO(kbaichoo): EDS cluster should be able to support loading it's
  // configuration from the CustomClusterType protobuf. Currently it does not.
  // See: https://github.com/envoyproxy/envoy/issues/28752
  if (!cluster.has_eds_cluster_config()) {
    return absl::InvalidArgumentError("cannot create an EDS cluster without an EDS config");
  }

  absl::StatusOr<std::unique_ptr<EdsClusterImpl>> cluster_or_error =
      EdsClusterImpl::create(cluster, context);
  RETURN_IF_NOT_OK(cluster_or_error.status());
  return std::make_pair(std::move(*cluster_or_error), nullptr);
}

bool EdsClusterImpl::validateAllLedsUpdated() const {
  // Iterate through all LEDS based localities, and if they are all updated return true.
  for (const auto& [_, leds_subscription] : leds_localities_) {
    if (!leds_subscription->isUpdated()) {
      return false;
    }
  }
  return true;
}

/**
 * Static registration for the Eds cluster factory. @see RegisterFactory.
 */
REGISTER_FACTORY(EdsClusterFactory, ClusterFactory);

} // namespace Upstream
} // namespace Envoy
