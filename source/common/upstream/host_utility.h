#pragma once

#include <cstdint>
#include <string>

#include "envoy/stats/primitive_stats.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "absl/functional/function_ref.h"

namespace Envoy {
namespace Upstream {

using CommonLbConfigProto = envoy::config::cluster::v3::Cluster::CommonLbConfig;

/**
 * Utility functions for hosts.
 */
class HostUtility {
public:
  using HostStatusSet = std::bitset<32>;

  /**
   * Convert a host's health flags into a debug string.
   */
  static std::string healthFlagsToString(const Host& host);

  // A utility function to create override host status from lb config.
  static HostStatusSet createOverrideHostStatus(const CommonLbConfigProto& common_config);

  // Status of override host selection.
  enum class OverrideHostSelectionStatus {
    // Host was successfully selected.
    Success,
    // Host was not found in the host map.
    NotFound,
    // Host was found but is not healthy.
    Unhealthy,
  };

  // Result of attempting to select an override host from the host map.
  struct OverrideHostSelectionResult {
    // The selected host, or nullptr if selection failed.
    HostConstSharedPtr host;
    // Whether strict mode was requested for the override.
    bool strict{false};
    // The status of the override host selection.
    OverrideHostSelectionStatus status{OverrideHostSelectionStatus::Success};
  };

  /**
   * A utility function to select override host from host map according to load balancer context.
   *
   * @return OverrideHostSelectionResult containing the selected host, whether strict mode was
   *         requested, and the reason for the selection outcome.
   */
  static OverrideHostSelectionResult selectOverrideHost(const HostLookupMap* host_map,
                                                        HostStatusSet status,
                                                        LoadBalancerContext* context);
  static OverrideHostSelectionResult
  selectOverrideHost(const HostLookupMap* host_map, HostStatusSet status,
                     const LoadBalancerContext::OverrideHost& override_host);

  // Iterate over all per-endpoint metrics, for clusters with `per_endpoint_stats` enabled.
  static void
  forEachHostMetric(const ClusterManager& cluster_manager,
                    const std::function<void(Stats::PrimitiveCounterSnapshot&& metric)>& counter_cb,
                    const std::function<void(Stats::PrimitiveGaugeSnapshot&& metric)>& gauge_cb);

  /**
   * Invokes `callback(HostLbPolicyData&)` for each load-balancing-policy data entry on `host` whose
   * receivesOrcaLoadReport() is true.
   */
  static void forEachOrcaLoadReportRecipient(const HostDescription& host,
                                             absl::FunctionRef<void(HostLbPolicyData&)> callback);

  /**
   * Passes `result` to each load-balancing-policy data entry on `host` whose
   * receivesUpstreamRequestResult() is true.
   */
  static void reportUpstreamRequestResult(const HostDescription& host,
                                          const UpstreamRequestResult& result);

  /**
   * @return true if a load-balancing-policy data entry on `host` has
   * receivesUpstreamRequestResult() true.
   */
  static bool receivesUpstreamRequestResult(const HostDescription& host);

  /**
   * Charges a request issued to a host for EDS load reporting: increments HostStats::rq_total_
   * and HostStats::rq_active_ and marks the host load updates of the host's cluster. rq_active_
   * is decremented directly when the request completes; that is not a host load update.
   *
   * The per-host load report stats (rq_total_, rq_success_ and rq_error_) must only be updated
   * through these helpers, which increment the host stat first and mark
   * ClusterInfo::hostLoadUpdates() second; see the documentation of HostLoadUpdates in
   * envoy/upstream/upstream.h. The host load updates are only marked if
   * envoy.restart_features.lrs_skip_idle_clusters is enabled.
   *
   * @param host the upstream host to charge.
   */
  static void chargeRequestIssued(const HostDescription& host);

  /**
   * Charges a successful request to a host for EDS load reporting: increments
   * HostStats::rq_success_ and marks the host load updates of the host's cluster.
   *
   * @param host the upstream host to charge.
   */
  static void chargeRequestSuccess(const HostDescription& host);

  /**
   * Charges a failed request to a host for EDS load reporting: increments HostStats::rq_error_
   * and marks the host load updates of the host's cluster.
   *
   * @param host the upstream host to charge.
   */
  static void chargeRequestError(const HostDescription& host);

  /**
   * Latches HostStats::rq_total_ for load reporting.
   *
   * @param host the upstream host whose issued request counter to latch.
   * @return uint64_t the latched delta of HostStats::rq_total_.
   */
  static uint64_t latchRequestIssued(const HostDescription& host);

  /**
   * Latches HostStats::rq_success_ for load reporting.
   *
   * @param host the upstream host whose successful request counter to latch.
   * @return uint64_t the latched delta of HostStats::rq_success_.
   */
  static uint64_t latchRequestSuccess(const HostDescription& host);

  /**
   * Latches HostStats::rq_error_ for load reporting.
   *
   * @param host the upstream host whose failed request counter to latch.
   * @return uint64_t the latched delta of HostStats::rq_error_.
   */
  static uint64_t latchRequestError(const HostDescription& host);
};

} // namespace Upstream
} // namespace Envoy
