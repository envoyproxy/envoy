#include "source/common/upstream/host_utility.h"

#include <string>

#include "source/common/config/well_known_names.h"

namespace Envoy {
namespace Upstream {
namespace {

void setHealthFlag(Upstream::Host::HealthFlag flag, const Host& host, std::string& health_status) {
  switch (flag) {
  case Host::HealthFlag::FAILED_ACTIVE_HC: {
    if (host.healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC)) {
      health_status += "/failed_active_hc";
    }
    break;
  }

  case Host::HealthFlag::FAILED_OUTLIER_CHECK: {
    if (host.healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
      health_status += "/failed_outlier_check";
    }
    break;
  }

  case Host::HealthFlag::FAILED_EDS_HEALTH: {
    if (host.healthFlagGet(Host::HealthFlag::FAILED_EDS_HEALTH)) {
      health_status += "/failed_eds_health";
    }
    break;
  }

  case Host::HealthFlag::DEGRADED_ACTIVE_HC: {
    if (host.healthFlagGet(Host::HealthFlag::DEGRADED_ACTIVE_HC)) {
      health_status += "/degraded_active_hc";
    }
    break;
  }

  case Host::HealthFlag::DEGRADED_EDS_HEALTH: {
    if (host.healthFlagGet(Host::HealthFlag::DEGRADED_EDS_HEALTH)) {
      health_status += "/degraded_eds_health";
    }
    break;
  }

  case Host::HealthFlag::DEGRADED_OUTLIER_DETECTION: {
    if (host.healthFlagGet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION)) {
      health_status += "/degraded_outlier_detection";
    }
    break;
  }

  case Host::HealthFlag::PENDING_DYNAMIC_REMOVAL: {
    if (host.healthFlagGet(Host::HealthFlag::PENDING_DYNAMIC_REMOVAL)) {
      health_status += "/pending_dynamic_removal";
    }
    break;
  }

  case Host::HealthFlag::PENDING_ACTIVE_HC: {
    if (host.healthFlagGet(Host::HealthFlag::PENDING_ACTIVE_HC)) {
      health_status += "/pending_active_hc";
    }
    break;
  }

  case Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL: {
    if (host.healthFlagGet(Host::HealthFlag::EXCLUDED_VIA_IMMEDIATE_HC_FAIL)) {
      health_status += "/excluded_via_immediate_hc_fail";
    }
    break;
  }

  case Host::HealthFlag::ACTIVE_HC_TIMEOUT: {
    if (host.healthFlagGet(Host::HealthFlag::ACTIVE_HC_TIMEOUT)) {
      health_status += "/active_hc_timeout";
    }
    break;
  }

  case Host::HealthFlag::EDS_STATUS_DRAINING: {
    if (host.healthFlagGet(Host::HealthFlag::EDS_STATUS_DRAINING)) {
      health_status += "/eds_status_draining";
    }
    break;
  }
  }
}

void forEachLbPolicyDataIf(const HostDescription& host, bool (HostLbPolicyData::*receives)() const,
                           absl::FunctionRef<void(HostLbPolicyData&)> callback) {
  for (size_t i = 0; i < host.lbPolicyDataCount(); ++i) {
    OptRef<HostLbPolicyData> data = host.lbPolicyDataAt(i);
    if (data.has_value() && ((*data).*receives)()) {
      callback(*data);
    }
  }
}

} // namespace

std::string HostUtility::healthFlagsToString(const Host& host) {
  std::string health_status;

  // Invokes setHealthFlag for each health flag.
#define SET_HEALTH_FLAG(name, notused)                                                             \
  setHealthFlag(Upstream::Host::HealthFlag::name, host, health_status);
  HEALTH_FLAG_ENUM_VALUES(SET_HEALTH_FLAG)
#undef SET_HEALTH_FLAG

  if (health_status.empty()) {
    return "healthy";
  } else {
    return health_status;
  }
}

HostUtility::HostStatusSet HostUtility::createOverrideHostStatus(
    const envoy::config::cluster::v3::Cluster::CommonLbConfig& common_config) {
  HostStatusSet override_host_status;

  if (!common_config.has_override_host_status()) {
    // No override host status and [UNKNOWN, HEALTHY, DEGRADED] will be applied by default.
    override_host_status.set(static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::UNKNOWN));
    override_host_status.set(static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::HEALTHY));
    override_host_status.set(
        static_cast<uint32_t>(envoy::config::core::v3::HealthStatus::DEGRADED));
    return override_host_status;
  }

  for (auto single_status : common_config.override_host_status().statuses()) {
    switch (static_cast<envoy::config::core::v3::HealthStatus>(single_status)) {
      PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
    case envoy::config::core::v3::HealthStatus::UNKNOWN:
    case envoy::config::core::v3::HealthStatus::HEALTHY:
    case envoy::config::core::v3::HealthStatus::UNHEALTHY:
    case envoy::config::core::v3::HealthStatus::DRAINING:
    case envoy::config::core::v3::HealthStatus::TIMEOUT:
    case envoy::config::core::v3::HealthStatus::DEGRADED:
      override_host_status.set(static_cast<uint32_t>(single_status));
      break;
    }
  }
  return override_host_status;
}

HostUtility::OverrideHostSelectionResult
HostUtility::selectOverrideHost(const HostLookupMap* host_map, HostStatusSet status,
                                LoadBalancerContext* context) {
  if (context == nullptr) {
    return {};
  }

  OptRef<const Upstream::LoadBalancerContext::OverrideHost> override_host =
      context->overrideHostToSelect();
  if (!override_host.has_value()) {
    return {};
  }

  return selectOverrideHost(host_map, status, *override_host);
}

HostUtility::OverrideHostSelectionResult
HostUtility::selectOverrideHost(const HostLookupMap* host_map, HostStatusSet status,
                                const LoadBalancerContext::OverrideHost& override_host) {
  const bool strict_mode = override_host.strict;

  if (host_map == nullptr) {
    return {nullptr, strict_mode, OverrideHostSelectionStatus::NotFound};
  }

  HostConstSharedPtr host = host_map->findHost(override_host.host);

  // The override host cannot be found in the host map.
  if (host == nullptr) {
    return {nullptr, strict_mode, OverrideHostSelectionStatus::NotFound};
  }

  if (status[static_cast<uint32_t>(host->healthStatus())]) {
    return {host, strict_mode, OverrideHostSelectionStatus::Success};
  }
  return {nullptr, strict_mode, OverrideHostSelectionStatus::Unhealthy};
}

void HostUtility::forEachHostMetric(
    const ClusterManager& cluster_manager,
    const std::function<void(Stats::PrimitiveCounterSnapshot&& metric)>& counter_cb,
    const std::function<void(Stats::PrimitiveGaugeSnapshot&& metric)>& gauge_cb) {
  cluster_manager.forEachActiveCluster([&](const Cluster& cluster) {
    Upstream::ClusterInfoConstSharedPtr cluster_info = cluster.info();
    if (cluster_info->perEndpointStatsEnabled()) {
      const std::string cluster_name =
          Stats::Utility::sanitizeStatsName(cluster_info->observabilityName());

      for (auto& host_set : cluster.prioritySet().hostSetsPerPriority()) {
        for (auto& host : host_set->hosts()) {
          absl::string_view endpoint_observability_name = host->observabilityName();
          Network::Address::InstanceConstSharedPtr address;
          if (endpoint_observability_name.empty()) {
            // Only logical host will have empty observability name for now.
            address = host->address();
            endpoint_observability_name = address->asStringView();
          }

          Stats::TagVector tags;
          tags.reserve(3);
          tags.emplace_back(Stats::Tag{Envoy::Config::TagNames::get().CLUSTER_NAME, cluster_name});
          tags.emplace_back(
              Stats::Tag{"envoy.endpoint_address", std::string(endpoint_observability_name)});

          const auto& hostname = host->hostname();
          if (!hostname.empty()) {
            tags.push_back({"envoy.endpoint_hostname", hostname});
          }

          auto set_metric_metadata = [&](absl::string_view metric_name,
                                         Stats::PrimitiveMetricMetadata& metric) {
            metric.setName(absl::StrCat(
                "cluster.", cluster_name, ".endpoint.",
                Stats::Utility::sanitizeStatsName(endpoint_observability_name), ".", metric_name));
            metric.setTagExtractedName(absl::StrCat("cluster.endpoint.", metric_name));
            metric.setTags(tags);

            // Validate that all components were sanitized.
            ASSERT(metric.name() == Stats::Utility::sanitizeStatsName(metric.name()));
            ASSERT(metric.tagExtractedName() ==
                   Stats::Utility::sanitizeStatsName(metric.tagExtractedName()));
          };

          for (auto& [metric_name, primitive] : host->counters()) {
            Stats::PrimitiveCounterSnapshot metric(primitive.get());
            set_metric_metadata(metric_name, metric);

            counter_cb(std::move(metric));
          }

          auto gauges = host->gauges();

          // Add synthetic "healthy" gauge.
          Stats::PrimitiveGauge healthy_gauge;
          healthy_gauge.set((host->coarseHealth() == Host::Health::Healthy) ? 1 : 0);
          gauges.emplace_back(absl::string_view("healthy"), healthy_gauge);

          for (auto& [metric_name, primitive] : gauges) {
            Stats::PrimitiveGaugeSnapshot metric(primitive.get());
            set_metric_metadata(metric_name, metric);
            gauge_cb(std::move(metric));
          }
        }
      }
    }
  });
}

void HostUtility::forEachOrcaLoadReportRecipient(
    const HostDescription& host, absl::FunctionRef<void(HostLbPolicyData&)> callback) {
  forEachLbPolicyDataIf(host, &HostLbPolicyData::receivesOrcaLoadReport, callback);
}

void HostUtility::reportUpstreamRequestResult(const HostDescription& host,
                                              const UpstreamRequestResult& result) {
  forEachLbPolicyDataIf(
      host, &HostLbPolicyData::receivesUpstreamRequestResult,
      [&result](HostLbPolicyData& data) { data.onUpstreamRequestResult(result); });
}

bool HostUtility::receivesUpstreamRequestResult(const HostDescription& host) {
  bool receives = false;
  forEachLbPolicyDataIf(host, &HostLbPolicyData::receivesUpstreamRequestResult,
                        [&receives](HostLbPolicyData&) { receives = true; });
  return receives;
}

// The host stat is updated first and the host load updates of the cluster are marked second, see
// HostLoadUpdates.
void HostUtility::chargeRequestIssued(const HostDescription& host) {
  host.stats().rq_total_.inc();
  host.stats().rq_active_.inc();
  host.cluster().hostLoadUpdates().mark();
}

void HostUtility::chargeRequestSuccess(const HostDescription& host) {
  host.stats().rq_success_.inc();
  host.cluster().hostLoadUpdates().mark();
}

void HostUtility::chargeRequestError(const HostDescription& host) {
  host.stats().rq_error_.inc();
  host.cluster().hostLoadUpdates().mark();
}

uint64_t HostUtility::latchRequestIssued(const HostDescription& host) {
  return host.stats().rq_total_.latch();
}

uint64_t HostUtility::latchRequestSuccess(const HostDescription& host) {
  return host.stats().rq_success_.latch();
}

uint64_t HostUtility::latchRequestError(const HostDescription& host) {
  return host.stats().rq_error_.latch();
}

} // namespace Upstream
} // namespace Envoy
