#pragma once

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/time.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/network/address.h"
#include "envoy/network/transport_socket.h"
#include "envoy/stats/primitive_stats_macros.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/upstream/health_check_host_monitor.h"
#include "envoy/upstream/outlier_detection.h"
#include "envoy/upstream/resource_manager.h"

#include "absl/strings/string_view.h"
#include "xds/data/orca/v3/orca_load_report.pb.h"

namespace Envoy {
namespace StreamInfo {
class StreamInfo;
} // namespace StreamInfo
namespace Upstream {

class HostUtility;

using OrcaLoadReport = xds::data::orca::v3::OrcaLoadReport;

using MetadataConstSharedPtr = std::shared_ptr<const envoy::config::core::v3::Metadata>;

/**
 * All per host stats. @see stats_macros.h
 *
 * {rq_success, rq_error} have specific semantics driven by the needs of EDS load reporting. See
 * envoy.api.v2.endpoint.UpstreamLocalityStats for the definitions of success/error. These are
 * latched by LoadStatsReporter interface implementations, independent of the normal stats sink
 * flushing.
 *
 * The stats are split into public and private groups. Updates to `rq_error_`,
 * `rq_success_` and `rq_total_` must be made using helper methods in
 * Envoy::Upstream::HostUtility, to keep track of clusters that have load to
 * report.
 */
#define ALL_PUBLIC_HOST_STATS_1(COUNTER, GAUGE)                                                    \
  COUNTER(cx_connect_fail)                                                                         \
  COUNTER(cx_total)

#define ALL_PRIVATE_HOST_STATS_1(COUNTER)                                                          \
  COUNTER(rq_error)                                                                                \
  COUNTER(rq_success)

#define ALL_PUBLIC_HOST_STATS_2(COUNTER, GAUGE)                                                    \
  COUNTER(rq_timeout)                                                                              \
  GAUGE(cx_active)                                                                                 \
  GAUGE(rq_active)                                                                                 \
  GAUGE(rq_pending_active)

#define ALL_PRIVATE_HOST_STATS_2(COUNTER) COUNTER(rq_total)

/**
 * All per host stats defined. @see stats_macros.h
 */
struct HostStats {
  ALL_PUBLIC_HOST_STATS_1(GENERATE_PRIMITIVE_COUNTER_STRUCT, GENERATE_PRIMITIVE_GAUGE_STRUCT);
  ALL_PUBLIC_HOST_STATS_2(GENERATE_PRIMITIVE_COUNTER_STRUCT, GENERATE_PRIMITIVE_GAUGE_STRUCT);
  // Provide access to name,counter pairs, sorted by name.
  std::vector<std::pair<absl::string_view, Stats::PrimitiveCounterReference>> counters() {
    return std::vector<std::pair<absl::string_view, Stats::PrimitiveCounterReference>>{
        ALL_PUBLIC_HOST_STATS_1(PRIMITIVE_COUNTER_NAME_AND_REFERENCE, IGNORE_PRIMITIVE_GAUGE)
            ALL_PRIVATE_HOST_STATS_1(PRIMITIVE_COUNTER_NAME_AND_REFERENCE) ALL_PUBLIC_HOST_STATS_2(
                PRIMITIVE_COUNTER_NAME_AND_REFERENCE, IGNORE_PRIMITIVE_GAUGE)
                ALL_PRIVATE_HOST_STATS_2(PRIMITIVE_COUNTER_NAME_AND_REFERENCE)};
  }

  // Provide access to name,gauge pairs.
  std::vector<std::pair<absl::string_view, Stats::PrimitiveGaugeReference>> gauges() {
    return {
        ALL_PUBLIC_HOST_STATS_1(IGNORE_PRIMITIVE_COUNTER, PRIMITIVE_GAUGE_NAME_AND_REFERENCE)
            ALL_PUBLIC_HOST_STATS_2(IGNORE_PRIMITIVE_COUNTER, PRIMITIVE_GAUGE_NAME_AND_REFERENCE)};
  }

  // Read-only accessors for private load-reporting request counters. Mutations must go through
  // Envoy::Upstream::HostUtility so ClusterInfo::hostLoadUpdates() stays consistent.
  const Stats::PrimitiveCounter& rqError() const { return rq_error_; }
  const Stats::PrimitiveCounter& rqSuccess() const { return rq_success_; }
  const Stats::PrimitiveCounter& rqTotal() const { return rq_total_; }

  friend class HostUtility;

private:
  ALL_PRIVATE_HOST_STATS_1(GENERATE_PRIMITIVE_COUNTER_STRUCT);
  ALL_PRIVATE_HOST_STATS_2(GENERATE_PRIMITIVE_COUNTER_STRUCT);
};

/**
 * Weakly-named load metrics to be reported as EndpointLoadMetricStats. Individual stats are
 * accumulated by calling add(), which combines stats with the same name. The aggregated stats are
 * retrieved by calling latch(), which also clears the current load metrics.
 */
class LoadMetricStats {
public:
  virtual ~LoadMetricStats() = default;

  struct Stat {
    uint64_t num_requests_with_metric = 0;
    double total_metric_value = 0.0;
  };

  using StatMap = absl::flat_hash_map<std::string, Stat>;
  using StatMapPtr = std::unique_ptr<StatMap>;

  // Adds the given stat to the map. If the stat already exists in the map, then the stat is
  // combined with the existing map entry by incrementing num_requests_with_metric and summing the
  // total_metric_value fields. Otherwise, the stat is added with the provided value to the map,
  // which retains all entries until the next call to latch(). This allows metrics to be added
  // whose keys may not necessarily be known at startup time.
  virtual void add(const absl::string_view key, double value) PURE;

  // Returns an owning pointer to the current load metrics and clears the map.
  virtual StatMapPtr latch() PURE;
};

/**
 * How one attempt of an upstream HTTP request to a host went, as Envoy observed it.
 */
struct UpstreamRequestResult {
  // The status of the response headers the host sent, as the codec decoded them, so the 200 of a
  // successful HTTP/2 or HTTP/3 upgrade arrives as 101. It is empty when the attempt ended before
  // final response headers arrived, such as on a timeout, a reset, a cancelled hedge or a
  // downstream disconnect.
  std::optional<uint64_t> response_code;
  // The time from when the codec took the whole request, or its headers if the response headers
  // arrived first, until the host's response headers arrived. When no final response headers
  // arrived, the time from when the codec took the whole request until the attempt ended, which
  // says how long Envoy waited, not how fast the host answered. For a CONNECT or upgrade request
  // whose body Envoy holds until the host answers, the request headers count as the whole request.
  std::chrono::nanoseconds latency{0};
};

/**
 * Base interface for attaching LbPolicy-specific data to individual hosts.
 * This allows LbPolicy implementations to store per-host data that is used
 * to make load balancing decisions.
 */
class HostLbPolicyData {
public:
  virtual ~HostLbPolicyData() = default;

  /**
   * @return true if this host data wants router ORCA callbacks.
   */
  virtual bool receivesOrcaLoadReport() const PURE;

  /**
   * Invoked when a new orca report is received for this upstream host to
   * update the host lb policy data.
   * NOTE: this method may be called concurrently from multiple threads.
   * Please ensure that the implementation is thread-safe.
   *
   * @param report supplies the ORCA load report of this upstream host.
   * @param stream_info carries the downstream stream info for in-band reports and is empty for
   *        out-of-band (OOB) reports.
   */
  virtual absl::Status onOrcaLoadReport(const OrcaLoadReport& /*report*/,
                                        OptRef<const StreamInfo::StreamInfo> /*stream_info*/) {
    return absl::OkStatus();
  }

  /**
   * @return true if this host data wants onUpstreamRequestResult() callbacks. Envoy reads it
   *         when it selects the host for an attempt and again for each report, so it should not
   *         change once the host data is attached.
   */
  virtual bool receivesUpstreamRequestResult() const { return false; }

  /**
   * Invoked at most once for each attempt of an HTTP request that Envoy sent to this host through
   * an upstream HTTP filter chain, as the router and a TCP proxy tunnel with upstream HTTP filters
   * do. It is called when the host's final response headers arrive, before upstream HTTP filters
   * and the router see them, or when the attempt ends without final response headers after the
   * whole request was sent. Retried attempts and cancelled hedges are reported too. An attempt that
   * ends without final response headers before the whole request was sent, such as on an upstream
   * HTTP filter local reply, a client disconnect or a host reset during the upload, is not
   * reported. One that ends after it, an upstream HTTP filter local reply included, is reported
   * without a status. For a CONNECT or upgrade request whose body Envoy holds until the host
   * answers, the request headers count as the whole request. An attempt whose response Envoy
   * synthesizes before the request headers are sent, as the TCP and UDP upstreams do, is not
   * reported. A response that an upstream extension makes after that, as a dynamic module HTTP-TCP
   * bridge can, is reported as the host's.
   * NOTE: this method runs inline on the thread that runs the request, so it should be cheap and
   * must not block. It may be called concurrently from multiple threads, including the main thread
   * when an async client request runs there. Please ensure that the implementation is thread-safe.
   *
   * @param result supplies how the attempt ended.
   */
  virtual void onUpstreamRequestResult(const UpstreamRequestResult& /*result*/) {}
};

using HostLbPolicyDataPtr = std::unique_ptr<HostLbPolicyData>;

class ClusterInfo;

/**
 * A description of an upstream host.
 */
class HostDescription {
public:
  using AddressVector = std::vector<Network::Address::InstanceConstSharedPtr>;
  using SharedConstAddressVector = std::shared_ptr<const AddressVector>;

  virtual ~HostDescription() = default;

  /**
   * @return whether the host is a canary.
   */
  virtual bool canary() const PURE;

  /**
   * Update the canary status of the host.
   */
  virtual void canary(bool is_canary) PURE;

  /**
   * @return the metadata associated with this host
   */
  virtual MetadataConstSharedPtr metadata() const PURE;

  /**
   * @return the hash of the metadata associated with this host, or 0 if no metadata. The first call
   * after the metadata is set computes the hash, and later calls return the cached value.
   */
  virtual std::size_t metadataHash() const PURE;

  /**
   * Set the current metadata.
   */
  virtual void metadata(MetadataConstSharedPtr new_metadata) PURE;

  /**
   * @return the cluster the host is a member of.
   */
  virtual const ClusterInfo& cluster() const PURE;

  /**
   * @return true if the cluster can create a connection for this priority, false otherwise.
   * @param priority the priority the connection would have.
   */
  virtual bool canCreateConnection(Upstream::ResourcePriority priority) const PURE;

  /**
   * @return the host's outlier detection monitor.
   */
  virtual Outlier::DetectorHostMonitor& outlierDetector() const PURE;

  /**
   * Set the host's outlier detector monitor. Outlier detector monitors are assumed to be thread
   * safe, however a new outlier detector monitor must be installed before the host is used across
   * threads. Thus, this routine should only be called on the main thread before the host is used
   * across threads.
   */
  virtual void setOutlierDetector(Outlier::DetectorHostMonitorPtr&& outlier_detector) PURE;

  /**
   * @return the host's health checker monitor.
   */
  virtual HealthCheckHostMonitor& healthChecker() const PURE;

  /**
   * Set the host's health checker monitor. Monitors are assumed to be thread safe, however
   * a new monitor must be installed before the host is used across threads. Thus,
   * this routine should only be called on the main thread before the host is used across threads.
   */
  virtual void setHealthChecker(HealthCheckHostMonitorPtr&& health_checker) PURE;

  /**
   * @return The hostname used as the host header for health checking.
   */
  virtual const std::string& hostnameForHealthChecks() const PURE;

  /**
   * @return the hostname associated with the host if any.
   * Empty string "" indicates that hostname is not a DNS name.
   */
  virtual const std::string& hostname() const PURE;

  /**
   * @return the observability name associated with the host. Used in per-endpoint stats and other
   * observability surfaces. This is configured with
   * :ref:`stat_name <envoy_v3_api_field_config.endpoint.v3.Endpoint.stat_name>`. If this method
   * returns an empty string view, then the host's address should be used as fallback for the
   * observability name.
   */
  virtual absl::string_view observabilityName() const PURE;

  /**
   * @return the transport socket factory responsible for this host.
   */
  virtual Network::UpstreamTransportSocketFactory& transportSocketFactory() const PURE;

  /**
   * @return the address used to connect to the host.
   */
  virtual Network::Address::InstanceConstSharedPtr address() const PURE;

  /**
   * @return nullptr, or a optional list of additional addresses which the host
   *         resolved to. These addresses may be used to create upstream
   *         connections if the primary address is unreachable.
   *
   * The address-list is returned as a shared_ptr<const vector<...>> because in
   * some implements of HostDescription, the address-list can be mutated
   * asynchronously. Those implementations must use a lock to ensure this is
   * safe. However this is not sufficient when returning the addressList by
   * reference.
   *
   * Caller must check return-value for nullptr before accessing the vector.
   */
  virtual SharedConstAddressVector addressListOrNull() const PURE;

  /**
   * @return host specific stats.
   */
  virtual HostStats& stats() const PURE;

  /**
   * @return custom stats for multi-dimensional load balancing.
   */
  virtual LoadMetricStats& loadMetricStats() const PURE;

  /**
   * @return the locality of the host (deployment specific). This will be the default instance if
   *         unknown.
   */
  virtual const envoy::config::core::v3::Locality& locality() const PURE;

  /**
   * @return the metadata associated with the locality endpoints the host belongs to.
   */
  virtual const MetadataConstSharedPtr localityMetadata() const PURE;

  /**
   * @return the human readable name of the host's locality zone as a StatName.
   */
  virtual Stats::StatName localityZoneStatName() const PURE;

  /**
   * @return the address used to health check the host.
   */
  virtual Network::Address::InstanceConstSharedPtr healthCheckAddress() const PURE;

  /**
   * @return the address list health checks use for happy eyeballs, or nullptr if health checks
   *         connect to healthCheckAddress() alone.
   */
  virtual SharedConstAddressVector sortedHealthCheckAddressListOrNull() const PURE;

  /**
   * @return the address used to dial ORCA out-of-band load reporting streams
   *         (xds.service.orca.v3.OpenRcaService).
   */
  virtual Network::Address::InstanceConstSharedPtr orcaReportingAddress() const PURE;

  /**
   * @return the priority of the host.
   */
  virtual uint32_t priority() const PURE;

  /**
   * Set the current priority.
   */
  virtual void priority(uint32_t) PURE;

  /**
   * @return timestamp of when host has transitioned from unhealthy to
   *         healthy state via an active healthchecking.
   */
  virtual std::optional<MonotonicTime> lastHcPassTime() const PURE;

  /**
   * Set the timestamp of when the host has transitioned from unhealthy to healthy state via an
   * active health checking.
   */
  virtual void setLastHcPassTime(MonotonicTime last_hc_pass_time) PURE;

  /**
   * Resolve the transport socket factory to use for connections to this host.
   * @param dest_address the destination address for the connection.
   * @param metadata optional endpoint metadata for matching.
   * @param transport_socket_options optional transport socket options containing
   *        filter state shared from downstream for per-connection matching.
   * @return the resolved transport socket factory.
   */
  virtual Network::UpstreamTransportSocketFactory& resolveTransportSocketFactory(
      const Network::Address::InstanceConstSharedPtr& dest_address,
      const envoy::config::core::v3::Metadata* metadata,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options = nullptr) const PURE;

  /**
   * Add load balancing policy related data to the host.
   * NOTE: this method should only be called at main thread before the host is used
   * across worker threads.
   */
  virtual void addLbPolicyData(HostLbPolicyDataPtr lb_policy_data) PURE;

  /**
   * @return the number of load balancing policy data entries on the host.
   */
  virtual size_t lbPolicyDataCount() const PURE;

  /**
   * Get a load balancing policy related data entry by index.
   * @return the optional reference to the indexed load balancing policy related data.
   * Non-const reference is returned to allow the caller to modify the data if needed.
   * NOTE: the update to the data may be done at multiple threads concurrently and the caller
   * should ensure the thread safety of the data.
   */
  virtual OptRef<HostLbPolicyData> lbPolicyDataAt(size_t index) const PURE;

  /**
   * Get the typed load balancing policy related data of the host.
   * @return the optional reference to the typed load balancing policy related data of the host.
   */
  template <class HostLbPolicyDataType> OptRef<HostLbPolicyDataType> typedLbPolicyData() const {
    for (size_t i = 0; i < lbPolicyDataCount(); ++i) {
      auto data = lbPolicyDataAt(i);
      if (auto* typed_data = dynamic_cast<HostLbPolicyDataType*>(data.ptr());
          typed_data != nullptr) {
        return makeOptRefFromPtr(typed_data);
      }
    }
    return {};
  }
};

using HostDescriptionConstSharedPtr = std::shared_ptr<const HostDescription>;
using HostDescriptionOptConstRef = OptRef<const Upstream::HostDescription>;

#define ALL_TRANSPORT_SOCKET_MATCH_STATS(COUNTER) COUNTER(match_total)

/**
 * The stats for transport socket match.
 */
struct TransportSocketMatchStats {
  ALL_TRANSPORT_SOCKET_MATCH_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Library to determine what transport socket configuration to use for a given host.
 */
class TransportSocketMatcher {
public:
  struct MatchData {
    MatchData(Network::UpstreamTransportSocketFactory& factory, TransportSocketMatchStats& stats,
              std::string name)
        : factory_(factory), stats_(stats), name_(std::move(name)) {}
    Network::UpstreamTransportSocketFactory& factory_;
    TransportSocketMatchStats& stats_;
    std::string name_;
  };
  virtual ~TransportSocketMatcher() = default;

  /**
   * Resolve the transport socket configuration for a particular host.
   * @param endpoint_metadata the metadata of the given host.
   * @param locality_metadata the metadata of the host's locality.
   * @param transport_socket_options optional transport socket options from downstream connection
   *        that may contain SNI, ALPN, filter state, and other connection-specific data for
   *        transport socket selection.
   * @return the match information of the transport socket selected.
   */
  virtual MatchData resolve(
      const envoy::config::core::v3::Metadata* endpoint_metadata,
      const envoy::config::core::v3::Metadata* locality_metadata,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options = nullptr) const PURE;

  /**
   * @return true if all matches support ALPN, false otherwise.
   */
  virtual bool allMatchesSupportAlpn() const PURE;

  /**
   * @return true if the matcher uses filter state for transport socket selection. When true,
   *         transport socket resolution must be done per-connection with transport_socket_options.
   */
  virtual bool usesFilterState() const PURE;

  /**
   * @return the names of the transport socket matches configured on this matcher. The returned
   * views point at matcher-owned storage and are valid only for the duration of this call.
   */
  virtual std::vector<absl::string_view> matchNames() const PURE;
};

using TransportSocketMatcherPtr = std::unique_ptr<TransportSocketMatcher>;

} // namespace Upstream
} // namespace Envoy
