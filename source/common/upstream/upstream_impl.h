#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/common/optref.h"
#include "envoy/common/time.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/config/typed_metadata.h"
#include "envoy/event/timer.h"
#include "envoy/http/client_codec_factory.h"
#include "envoy/local_info/local_info.h"
#include "envoy/network/dns.h"
#include "envoy/network/filter.h"
#include "envoy/runtime/runtime.h"
#include "envoy/secret/secret_manager.h"
#include "envoy/server/filter_config.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/ssl/context_manager.h"
#include "envoy/stats/scope.h"
#include "envoy/thread_local/thread_local.h"
#include "envoy/upstream/cluster_factory.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/health_checker.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/locality.h"
#include "envoy/upstream/outlier_detection.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/callback_impl.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/logger.h"
#include "source/common/common/matchers.h"
#include "source/common/common/packed_struct.h"
#include "source/common/common/thread.h"
#include "source/common/config/metadata.h"
#include "source/common/config/well_known_names.h"
#include "source/common/http/filter_chain_helper.h"
#include "source/common/http/http1/codec_stats.h"
#include "source/common/http/http2/codec_stats.h"
#include "source/common/http/http3/codec_stats.h"
#include "source/common/init/manager_impl.h"
#include "source/common/network/utility.h"
#include "source/common/orca/orca_load_metrics.h"
#include "source/common/shared_pool/shared_pool.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/upstream/host_lookup_map.h"
#include "source/common/upstream/load_balancer_context_base.h"
#include "source/common/upstream/locality_pool.h"
#include "source/common/upstream/resource_manager_impl.h"
#include "source/common/upstream/transport_socket_match_impl.h"
#include "source/common/upstream/upstream_factory_context_impl.h"
#include "source/extensions/upstreams/http/config.h"
#include "source/extensions/upstreams/tcp/config.h"
#include "source/server/transport_socket_config_impl.h"

#include "absl/container/inlined_vector.h"
#include "absl/container/node_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Upstream {

// Priority levels and localities are considered overprovisioned with this factor.
static constexpr uint32_t kDefaultOverProvisioningFactor = 140;

using ClusterProto = envoy::config::cluster::v3::Cluster;

using UpstreamNetworkFilterConfigProviderManager =
    Filter::FilterConfigProviderManager<Network::FilterFactoryCb,
                                        Server::Configuration::UpstreamFactoryContext>;

Stats::ScopeSharedPtr
generateStatsScope(const envoy::config::cluster::v3::Cluster& config,
                   Server::Configuration::ServerFactoryContext& server_context);

class LegacyLbPolicyConfigHelper {
public:
  struct Result {
    TypedLoadBalancerFactory* factory;
    LoadBalancerConfigPtr config;
  };

  static absl::StatusOr<Result> getTypedLbConfigFromLegacyProtoWithoutSubset(
      Server::Configuration::ServerFactoryContext& factory_context, const ClusterProto& cluster);

  static absl::StatusOr<Result>
  getTypedLbConfigFromLegacyProto(Server::Configuration::ServerFactoryContext& factory_context,
                                  const ClusterProto& cluster);
};

/**
 * Null implementation of HealthCheckHostMonitor.
 */
class HealthCheckHostMonitorNullImpl : public HealthCheckHostMonitor {
public:
  // Upstream::HealthCheckHostMonitor
  void setUnhealthy(UnhealthyType) override {}
};

/**
 * Implementation of LoadMetricStats.
 */
class LoadMetricStatsImpl : public LoadMetricStats {
public:
  LoadMetricStatsImpl() = default;
  /**
   * @param host_load_updates the host load updates of the host's cluster, which are marked after
   *        every add() if envoy.restart_features.lrs_skip_idle_clusters is enabled, see
   *        HostLoadUpdates.
   */
  explicit LoadMetricStatsImpl(HostLoadUpdates& host_load_updates)
      : host_load_updates_(host_load_updates.enabled() ? &host_load_updates : nullptr) {}

  void add(const absl::string_view key, double value) override;
  StatMapPtr latch() override;

private:
  absl::Mutex mu_;
  StatMapPtr map_ ABSL_GUARDED_BY(mu_);
  HostLoadUpdates* const host_load_updates_{nullptr};
};

/**
 * Null host monitor implementation.
 */
class DetectorHostMonitorNullImpl : public Outlier::DetectorHostMonitor {
public:
  // Upstream::Outlier::DetectorHostMonitor
  uint32_t numEjections() override { return 0; }
  void putResult(Outlier::Result, std::optional<uint64_t>) override {}
  void putResponseTime(std::chrono::milliseconds) override {}
  const std::optional<MonotonicTime>& lastEjectionTime() override { return time_; }
  const std::optional<MonotonicTime>& lastUnejectionTime() override { return time_; }
  double successRate(SuccessRateMonitorType) const override { return -1; }

private:
  const std::optional<MonotonicTime> time_;
};

/**
 * Base implementation of most of Upstream::HostDescription, shared between
 * HostDescriptionImpl and LogicalHost, which is in
 * source/extensions/clusters/common/logical_host.h. These differ in threading.
 *
 * HostDescriptionImpl and HostImpl are intended to be initialized in the main
 * thread, and are thereafter read-only, and thus do not require locking.
 *
 * LogicalHostImpl is intended to be dynamically changed due to DNS resolution
 * and Happy Eyeballs from multiple threads, and thus requires an address_lock
 * and lock annotations to enforce this.
 *
 * The two level implementation inheritance allows most of the implementation
 * to be shared, but sinks the ones requiring different lock semantics into
 * the leaf subclasses.
 */
class HostDescriptionImplBase : virtual public HostDescription,
                                protected Logger::Loggable<Logger::Id::upstream> {
public:
  Network::UpstreamTransportSocketFactory& transportSocketFactory() const override {
    absl::ReaderMutexLock lock(metadata_mutex_);
    return socket_factory_;
  }

  bool canary() const override { return canary_; }
  void canary(bool is_canary) override { canary_ = is_canary; }

  // Metadata getter/setter.
  //
  // It's possible that the lock that guards the metadata will become highly contended (e.g.:
  // endpoints churning during a deploy of a large cluster). A possible improvement
  // would be to use TLS and post metadata updates from the main thread. This model would
  // possibly benefit other related and expensive computations too (e.g.: updating subsets).
  MetadataConstSharedPtr metadata() const override {
    absl::ReaderMutexLock lock(metadata_mutex_);
    return endpoint_metadata_;
  }
  std::size_t metadataHash() const override {
    absl::MutexLock lock(metadata_mutex_);
    if (endpoint_metadata_hash_ == 0 && endpoint_metadata_ != nullptr) {
      endpoint_metadata_hash_ = MessageUtil::hash(*endpoint_metadata_);
    }
    return endpoint_metadata_hash_;
  }
  void metadata(MetadataConstSharedPtr new_metadata) override {
    auto& new_socket_factory = resolveTransportSocketFactory(address(), new_metadata.get());
    {
      absl::WriterMutexLock lock(metadata_mutex_);
      endpoint_metadata_ = new_metadata;
      endpoint_metadata_hash_ = 0;
      // Update data members dependent on metadata.
      socket_factory_ = new_socket_factory;
    }
  }

  const ClusterInfo& cluster() const override { return *cluster_; }
  HealthCheckHostMonitor& healthChecker() const override {
    if (health_checker_) {
      return *health_checker_;
    }

    static HealthCheckHostMonitorNullImpl* null_health_checker =
        new HealthCheckHostMonitorNullImpl();
    return *null_health_checker;
  }

  bool canCreateConnection(Upstream::ResourcePriority priority) const override {
    if (stats().cx_active_.value() >= cluster().resourceManager(priority).maxConnectionsPerHost()) {
      return false;
    }
    return cluster().resourceManager(priority).connections().canCreate();
  }

  Outlier::DetectorHostMonitor& outlierDetector() const override {
    if (outlier_detector_) {
      return *outlier_detector_;
    }

    static DetectorHostMonitorNullImpl* null_outlier_detector = new DetectorHostMonitorNullImpl();
    return *null_outlier_detector;
  }
  HostStats& stats() const override { return stats_; }
  LoadMetricStats& loadMetricStats() const override { return load_metric_stats_; }
  const std::string& hostnameForHealthChecks() const override { return health_checks_hostname_; }
  const std::string& hostname() const override { return hostname_; }
  const envoy::config::core::v3::Locality& locality() const override { return *locality_; }
  const MetadataConstSharedPtr localityMetadata() const override { return locality_metadata_; }
  Stats::StatName localityZoneStatName() const override {
    return locality_->zone().empty() ? Stats::StatName() : locality_zone_stat_name_.statName();
  }
  uint32_t priority() const override { return priority_; }
  void priority(uint32_t priority) override { priority_ = priority; }
  Network::UpstreamTransportSocketFactory& resolveTransportSocketFactory(
      const Network::Address::InstanceConstSharedPtr& dest_address,
      const envoy::config::core::v3::Metadata* metadata,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options =
          nullptr) const override;
  std::optional<MonotonicTime> lastHcPassTime() const override { return last_hc_pass_time_; }

  void setHealthChecker(HealthCheckHostMonitorPtr&& health_checker) override {
    health_checker_ = std::move(health_checker);
  }

  void setOutlierDetector(Outlier::DetectorHostMonitorPtr&& outlier_detector) override {
    outlier_detector_ = std::move(outlier_detector);
  }

  void setLastHcPassTime(MonotonicTime last_hc_pass_time) override {
    last_hc_pass_time_.emplace(std::move(last_hc_pass_time));
  }

  void addLbPolicyData(HostLbPolicyDataPtr lb_policy_data) override {
    if (lb_policy_data != nullptr) {
      lb_policy_datas_.push_back(std::move(lb_policy_data));
    }
  }
  size_t lbPolicyDataCount() const override { return lb_policy_datas_.size(); }
  OptRef<HostLbPolicyData> lbPolicyDataAt(size_t index) const override {
    if (index >= lb_policy_datas_.size()) {
      return {};
    }
    return makeOptRefFromPtr(lb_policy_datas_[index].get());
  }

protected:
  HostDescriptionImplBase(
      ClusterInfoConstSharedPtr cluster, const std::string& hostname,
      Network::Address::InstanceConstSharedPtr dest_address,
      MetadataConstSharedPtr endpoint_metadata, MetadataConstSharedPtr locality_metadata,
      std::shared_ptr<const envoy::config::core::v3::Locality> locality,
      const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
      uint32_t priority, absl::Status& creation_status);

  /**
   * @return nullptr if address_list is empty, otherwise a shared_ptr copy of address_list.
   */
  static SharedConstAddressVector
  makeAddressListOrNull(const Network::Address::InstanceConstSharedPtr& address,
                        const AddressVector& address_list);

  /**
   * @return nullptr if address_list has fewer than 2 addresses (happy eyeballs does not
   * apply), otherwise a shared_ptr to a copy of address_list sorted with
   * Network::HappyEyeballsConnectionProvider::sortAddresses() using the cluster's happy
   * eyeballs config, or the default config if the cluster does not specify one. This is
   * computed once when the address list is created or refreshed so that connection
   * attempts do not re-sort it.
   */
  static SharedConstAddressVector makeSortedAddressListOrNull(const ClusterInfo& cluster,
                                                              const AddressVector& address_list);

  /**
   * @return sorted_address_list with any health check port override applied, or nullptr if health
   * checks use healthCheckAddress() alone (a single address or an explicit health check address).
   */
  static SharedConstAddressVector makeHealthCheckAddressListOrNull(
      const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
      const SharedConstAddressVector& sorted_address_list);

private:
  ClusterInfoConstSharedPtr cluster_;
  const std::string hostname_;
  const std::string health_checks_hostname_;
  std::atomic<bool> canary_;
  mutable absl::Mutex metadata_mutex_;
  MetadataConstSharedPtr endpoint_metadata_ ABSL_GUARDED_BY(metadata_mutex_);
  // Zero until metadataHash() computes it.
  mutable std::size_t endpoint_metadata_hash_ ABSL_GUARDED_BY(metadata_mutex_){0};
  const MetadataConstSharedPtr locality_metadata_;
  const std::shared_ptr<const envoy::config::core::v3::Locality> locality_;
  Stats::StatNameDynamicStorage locality_zone_stat_name_;
  mutable HostStats stats_;
  mutable LoadMetricStatsImpl load_metric_stats_;
  Outlier::DetectorHostMonitorPtr outlier_detector_;
  HealthCheckHostMonitorPtr health_checker_;
  std::atomic<uint32_t> priority_;
  std::reference_wrapper<Network::UpstreamTransportSocketFactory>
      socket_factory_ ABSL_GUARDED_BY(metadata_mutex_);
  std::optional<MonotonicTime> last_hc_pass_time_;
  // Inline capacity of 2 covers the typical case of 1-2 LB policies per host.
  absl::InlinedVector<HostLbPolicyDataPtr, 2> lb_policy_datas_;
};

/**
 * Final implementation of most of Upstream::HostDescription, providing const
 * of the address-related member variables.
 *
 * See also LogicalHostDescriptionImpl in
 * source/extensions/clusters/common/logical_host.h for a variant that allows
 * safe dynamic update to addresses.
 */
class HostDescriptionImpl : public HostDescriptionImplBase {
public:
  static absl::StatusOr<std::unique_ptr<HostDescriptionImpl>>
  create(ClusterInfoConstSharedPtr cluster, const std::string& hostname,
         Network::Address::InstanceConstSharedPtr dest_address,
         MetadataConstSharedPtr endpoint_metadata, MetadataConstSharedPtr locality_metadata,
         std::shared_ptr<const envoy::config::core::v3::Locality> locality,
         const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
         uint32_t priority, const AddressVector& address_list = {},
         absl::string_view stat_name = {});

  // HostDescription
  Network::Address::InstanceConstSharedPtr address() const override { return address_; }
  Network::Address::InstanceConstSharedPtr healthCheckAddress() const override {
    return health_check_address_;
  }
  Network::Address::InstanceConstSharedPtr orcaReportingAddress() const override {
    return address_;
  }
  SharedConstAddressVector addressListOrNull() const override { return address_list_or_null_; }
  SharedConstAddressVector sortedHealthCheckAddressListOrNull() const override {
    return sorted_health_check_address_list_or_null_;
  }
  absl::string_view observabilityName() const override {
    if (observability_name_.empty()) {
      ASSERT(address_ != nullptr);
      return address_->asStringView();
    }
    return observability_name_;
  }

protected:
  HostDescriptionImpl(
      absl::Status& creation_status, ClusterInfoConstSharedPtr cluster, const std::string& hostname,
      Network::Address::InstanceConstSharedPtr dest_address,
      MetadataConstSharedPtr endpoint_metadata, MetadataConstSharedPtr locality_metadata,
      std::shared_ptr<const envoy::config::core::v3::Locality> locality,
      const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
      uint32_t priority, const AddressVector& address_list = {}, absl::string_view stat_name = {});

  // Happy eyeballs sorted copy of the address list, or nullptr if the host does not have
  // multiple addresses. Set at construction and never changed; read by
  // HostImpl::sortedAddressListOrNull().
  const SharedConstAddressVector sorted_address_list_or_null_;
  // Happy eyeballs address list for health checks, see makeHealthCheckAddressListOrNull(). Set at
  // construction and never changed; read by HostImpl::createHealthCheckConnection().
  const SharedConstAddressVector sorted_health_check_address_list_or_null_;

private:
  // No locks are required in this implementation: all address-related member
  // variables are set at construction and never change. See
  // LogicalHostDescription in source/extensions/clusters/common/logical_host.h
  // for an alternative that supports dynamic update.
  const Network::Address::InstanceConstSharedPtr address_;
  const SharedConstAddressVector address_list_or_null_;
  const Network::Address::InstanceConstSharedPtr health_check_address_;
  const std::string observability_name_;
};

/**
 * Implementation of Upstream::Host.
 */
class HostImplBase : public Host,
                     protected Logger::Loggable<Logger::Id::upstream>,
                     public std::enable_shared_from_this<HostImplBase> {
public:
  HostImplBase(uint32_t initial_weight,
               const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
               const envoy::config::core::v3::HealthStatus health_status)
      : disable_active_health_check_(health_check_config.disable_active_health_check()) {
    // This EDS flags setting is still necessary for stats, configuration dump, canonical
    // coarseHealth() etc.
    HostImplBase::setEdsHealthStatus(health_status);
    HostImplBase::weight(initial_weight);
  }

  bool disableActiveHealthCheck() const override { return disable_active_health_check_; }
  void setDisableActiveHealthCheck(bool disable_active_health_check) override {
    disable_active_health_check_ = disable_active_health_check;
  }

  // Upstream::Host
  std::vector<std::pair<absl::string_view, Stats::PrimitiveCounterReference>>
  counters() const override {
    return stats().counters();
  }
  CreateConnectionData createConnection(
      Event::Dispatcher& dispatcher, const Network::ConnectionSocket::OptionsSharedPtr& options,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options) const override;
  CreateConnectionData createOrcaReportingConnection(
      Event::Dispatcher& dispatcher,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
      Network::UpstreamTransportSocketFactory& factory,
      Network::Address::InstanceConstSharedPtr orca_address) const override;

  std::vector<std::pair<absl::string_view, Stats::PrimitiveGaugeReference>>
  gauges() const override {
    return stats().gauges();
  }
  void healthFlagClear(HealthFlag flag) override { health_flags_ &= ~enumToInt(flag); }
  bool healthFlagGet(HealthFlag flag) const override { return health_flags_ & enumToInt(flag); }
  void healthFlagSet(HealthFlag flag) final { health_flags_ |= enumToInt(flag); }
  uint32_t healthFlagsGetAll() const override { return health_flags_; }
  void healthFlagsSetAll(uint32_t bits) override { health_flags_ |= bits; }

  void setLastHealthCheckHttpStatus(uint64_t status) override {
    last_hc_http_status_.store(status, std::memory_order_relaxed);
  }
  std::optional<uint64_t> lastHealthCheckHttpStatus() const override {
    const uint64_t status = last_hc_http_status_.load(std::memory_order_relaxed);
    return status == 0 ? std::nullopt : std::make_optional(status);
  }

  void setHealthCheckMetadata(absl::flat_hash_map<std::string, std::string>&& metadata) override {
    hc_metadata_ = std::move(metadata);
  }
  const absl::flat_hash_map<std::string, std::string>& healthCheckMetadata() const override {
    return hc_metadata_;
  }

  Host::HealthStatus healthStatus() const override {
    // Evaluate active health status first.

    // Active unhealthy.
    if (healthFlagsGet(enumToInt(HealthFlag::FAILED_ACTIVE_HC) |
                       enumToInt(HealthFlag::FAILED_OUTLIER_CHECK))) {
      return HealthStatus::UNHEALTHY;
    }

    // Eds unhealthy.
    if (eds_health_status_ == envoy::config::core::v3::UNHEALTHY ||
        eds_health_status_ == envoy::config::core::v3::DRAINING ||
        eds_health_status_ == envoy::config::core::v3::TIMEOUT) {
      return eds_health_status_;
    }

    // Active degraded.
    if (healthFlagGet(HealthFlag::DEGRADED_ACTIVE_HC)) {
      return HealthStatus::DEGRADED;
    }

    // Eds degraded or healthy.
    return eds_health_status_;
  }

  Host::Health coarseHealth() const override {
    // If any of the unhealthy flags are set, host is unhealthy.
    if (healthFlagsGet(enumToInt(HealthFlag::FAILED_ACTIVE_HC) |
                       enumToInt(HealthFlag::FAILED_OUTLIER_CHECK) |
                       enumToInt(HealthFlag::FAILED_EDS_HEALTH) |
                       enumToInt(HealthFlag::EDS_STATUS_DRAINING))) {
      return Host::Health::Unhealthy;
    }

    // If any of the degraded flags are set, host is degraded.
    if (healthFlagsGet(enumToInt(HealthFlag::DEGRADED_ACTIVE_HC) |
                       enumToInt(HealthFlag::DEGRADED_OUTLIER_DETECTION) |
                       enumToInt(HealthFlag::DEGRADED_EDS_HEALTH))) {
      return Host::Health::Degraded;
    }

    // The host must have no flags or be pending removal.
    ASSERT(health_flags_ == 0 || healthFlagGet(HealthFlag::PENDING_DYNAMIC_REMOVAL));
    return Host::Health::Healthy;
  }

  void setEdsHealthStatus(envoy::config::core::v3::HealthStatus eds_health_status) override {
    eds_health_status_ = eds_health_status;
    setEdsHealthFlag(eds_health_status);
  }
  Host::HealthStatus edsHealthStatus() const override {
    return Host::HealthStatus(eds_health_status_.load());
  }

  uint32_t weight() const override { return weight_; }
  void weight(uint32_t new_weight) override;
  bool used() const override { return handle_count_ > 0; }
  HostHandlePtr acquireHandle() const override {
    return std::make_unique<HostHandleImpl>(shared_from_this());
  }

protected:
  /**
   * @return the address list sorted for happy eyeballs connection attempts, or nullptr if
   * the host does not have multiple addresses. The list is computed once when the address
   * list is created or refreshed rather than on every connection attempt.
   */
  virtual SharedConstAddressVector sortedAddressListOrNull() const PURE;

  // Shared body of the createHealthCheckConnection() implementations. Connects to
  // health_check_address, or uses happy eyeballs over sorted_health_check_address_list if it is
  // non-null.
  CreateConnectionData createHealthCheckConnectionImpl(
      Event::Dispatcher& dispatcher,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
      const envoy::config::core::v3::Metadata* metadata,
      const Network::Address::InstanceConstSharedPtr& health_check_address,
      const SharedConstAddressVector& sorted_health_check_address_list) const;

  static CreateConnectionData
  createConnection(Event::Dispatcher& dispatcher, const ClusterInfo& cluster,
                   const Network::Address::InstanceConstSharedPtr& address,
                   const SharedConstAddressVector& sorted_address_list,
                   Network::UpstreamTransportSocketFactory& socket_factory,
                   const Network::ConnectionSocket::OptionsSharedPtr& options,
                   Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
                   HostDescriptionConstSharedPtr host,
                   bool count_additional_connection_attempts = true);
  static std::optional<Network::Address::InstanceConstSharedPtr> maybeGetProxyRedirectAddress(
      const Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
      HostDescriptionConstSharedPtr host,
      const Network::UpstreamTransportSocketFactory& socket_factory);
  // Shared body of createOrcaReportingConnection.
  CreateConnectionData
  createOrcaConnection(Event::Dispatcher& dispatcher,
                       Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
                       Network::UpstreamTransportSocketFactory& factory,
                       Network::Address::InstanceConstSharedPtr orca_address,
                       const Network::Address::InstanceConstSharedPtr& host_address,
                       const SharedConstAddressVector& sorted_address_list,
                       HostDescriptionConstSharedPtr host) const;

private:
  // Helper function to check multiple health flags at once.
  bool healthFlagsGet(uint32_t flags) const { return health_flags_ & flags; }

  void setEdsHealthFlag(envoy::config::core::v3::HealthStatus health_status);

  std::atomic<uint32_t> health_flags_{0};
  std::atomic<uint32_t> weight_;
  bool disable_active_health_check_;
  // TODO(wbpcode): should we store the EDS health status to health_flags_ to get unified status or
  // flag access? May be we could refactor HealthFlag to contain all these statuses and flags in the
  // future.
  std::atomic<Host::HealthStatus> eds_health_status_{
      envoy::config::core::v3::HealthStatus::UNKNOWN};
  // 0 indicates no status has been set.
  std::atomic<uint64_t> last_hc_http_status_{0};
  // Main thread only.
  absl::flat_hash_map<std::string, std::string> hc_metadata_;

  struct HostHandleImpl : HostHandle {
    HostHandleImpl(const std::shared_ptr<const HostImplBase>& parent) : parent_(parent) {
      parent->handle_count_++;
    }
    ~HostHandleImpl() override {
      if (const auto host = parent_.lock()) {
        ASSERT(host->handle_count_ > 0);
        host->handle_count_--;
      }
    }
    const std::weak_ptr<const HostImplBase> parent_;
  };
  mutable std::atomic<uint32_t> handle_count_{0};
};

class HostImpl : public HostImplBase, public HostDescriptionImpl {
public:
  static absl::StatusOr<std::unique_ptr<HostImpl>>
  create(ClusterInfoConstSharedPtr cluster, const std::string& hostname,
         Network::Address::InstanceConstSharedPtr address, MetadataConstSharedPtr endpoint_metadata,
         MetadataConstSharedPtr locality_metadata, uint32_t initial_weight,
         std::shared_ptr<const envoy::config::core::v3::Locality> locality,
         const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
         uint32_t priority, const envoy::config::core::v3::HealthStatus health_status,
         const AddressVector& address_list = {}, absl::string_view stat_name = {});

  // Upstream::Host
  CreateConnectionData createHealthCheckConnection(
      Event::Dispatcher& dispatcher,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
      const envoy::config::core::v3::Metadata* metadata) const override {
    return createHealthCheckConnectionImpl(dispatcher, std::move(transport_socket_options),
                                           metadata, healthCheckAddress(),
                                           sorted_health_check_address_list_or_null_);
  }

protected:
  HostImpl(absl::Status& creation_status, ClusterInfoConstSharedPtr cluster,
           const std::string& hostname, Network::Address::InstanceConstSharedPtr address,
           MetadataConstSharedPtr endpoint_metadata, MetadataConstSharedPtr locality_metadata,
           uint32_t initial_weight,
           std::shared_ptr<const envoy::config::core::v3::Locality> locality,
           const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
           uint32_t priority, const envoy::config::core::v3::HealthStatus health_status,
           const AddressVector& address_list = {}, absl::string_view stat_name = {})
      : HostImplBase(initial_weight, health_check_config, health_status),
        HostDescriptionImpl(creation_status, cluster, hostname, address, endpoint_metadata,
                            locality_metadata, locality, health_check_config, priority,
                            address_list, stat_name) {}

  // Upstream::HostImplBase
  SharedConstAddressVector sortedAddressListOrNull() const override {
    return sorted_address_list_or_null_;
  }
};

class HostsPerLocalityImpl : public HostsPerLocality {
public:
  HostsPerLocalityImpl() : HostsPerLocalityImpl(std::vector<HostVector>(), false) {}

  // Single locality constructor
  //
  // Parameter requirements:
  // 1. All entries in hosts must have the same locality.
  // 2. If has_local_locality is true, then the locality of all entries in hosts
  //    must be equal to the current envoy's locality.
  HostsPerLocalityImpl(const HostVector& hosts, bool has_local_locality = false)
      : HostsPerLocalityImpl(std::vector<HostVector>({hosts}), has_local_locality) {}

  // Multiple localities constructor
  //
  // locality_hosts must adhere to the following ordering constraints:
  // 1. All hosts within a single HostVector bucket must have the same locality
  // 2. No hosts in different HostVector buckets can have the same locality
  // 3. If has_local_locality is true, then the locality of all hosts in the first HostVector bucket
  //    must be equal to the current envoy's locality.
  // 4. All non-local HostVector buckets must be sorted in ascending order by the LocalityLess
  // comparator
  HostsPerLocalityImpl(std::vector<HostVector>&& locality_hosts, bool has_local_locality)
      : local_(has_local_locality), hosts_per_locality_(std::move(locality_hosts)) {
    ASSERT(!has_local_locality || !hosts_per_locality_.empty());
  }

  bool hasLocalLocality() const override { return local_; }
  const std::vector<HostVector>& get() const override { return hosts_per_locality_; }
  std::vector<HostsPerLocalityConstSharedPtr>
  filter(const std::vector<std::function<bool(const Host&)>>& predicate) const override;

  // The const shared pointer for the empty HostsPerLocalityImpl.
  static HostsPerLocalityConstSharedPtr empty() {
    static HostsPerLocalityConstSharedPtr empty = std::make_shared<HostsPerLocalityImpl>();
    return empty;
  }

private:
  // Does an entry exist for the local locality?
  bool local_{};
  // The first entry is for local hosts in the local locality.
  std::vector<HostVector> hosts_per_locality_;
};

/**
 * A class for management of the set of hosts for a given priority level.
 */
class HostSetImpl : public HostSet {
public:
  HostSetImpl(uint32_t priority, std::optional<bool> weighted_priority_health,
              std::optional<uint32_t> overprovisioning_factor)
      : priority_(priority), overprovisioning_factor_(overprovisioning_factor.has_value()
                                                          ? overprovisioning_factor.value()
                                                          : kDefaultOverProvisioningFactor),
        weighted_priority_health_(weighted_priority_health.value_or(false)),
        hosts_(new HostVector()), healthy_hosts_(new HealthyHostVector()),
        degraded_hosts_(new DegradedHostVector()), excluded_hosts_(new ExcludedHostVector()) {}

  /**
   * Install a callback that will be invoked when the host set membership changes.
   * @param callback supplies the callback to invoke.
   * @return Common::CallbackHandlePtr the callback handle.
   */
  ABSL_MUST_USE_RESULT Common::CallbackHandlePtr
  addPriorityUpdateCb(PrioritySet::PriorityUpdateCb callback) const {
    return member_update_cb_helper_.add(callback);
  }

  // Upstream::HostSet
  const HostVector& hosts() const override { return *hosts_; }
  HostVectorConstSharedPtr hostsPtr() const override { return hosts_; }
  const HostVector& healthyHosts() const override { return healthy_hosts_->get(); }
  HealthyHostVectorConstSharedPtr healthyHostsPtr() const override { return healthy_hosts_; }
  const HostVector& degradedHosts() const override { return degraded_hosts_->get(); }
  DegradedHostVectorConstSharedPtr degradedHostsPtr() const override { return degraded_hosts_; }
  const HostVector& excludedHosts() const override { return excluded_hosts_->get(); }
  ExcludedHostVectorConstSharedPtr excludedHostsPtr() const override { return excluded_hosts_; }
  const HostsPerLocality& hostsPerLocality() const override { return *hosts_per_locality_; }
  HostsPerLocalityConstSharedPtr hostsPerLocalityPtr() const override {
    return hosts_per_locality_;
  }
  const HostsPerLocality& healthyHostsPerLocality() const override {
    return *healthy_hosts_per_locality_;
  }
  HostsPerLocalityConstSharedPtr healthyHostsPerLocalityPtr() const override {
    return healthy_hosts_per_locality_;
  }
  const HostsPerLocality& degradedHostsPerLocality() const override {
    return *degraded_hosts_per_locality_;
  }
  HostsPerLocalityConstSharedPtr degradedHostsPerLocalityPtr() const override {
    return degraded_hosts_per_locality_;
  }
  const HostsPerLocality& excludedHostsPerLocality() const override {
    return *excluded_hosts_per_locality_;
  }
  HostsPerLocalityConstSharedPtr excludedHostsPerLocalityPtr() const override {
    return excluded_hosts_per_locality_;
  }
  LocalityWeightsConstSharedPtr localityWeights() const override { return locality_weights_; }
  uint32_t priority() const override { return priority_; }
  uint32_t overprovisioningFactor() const override { return overprovisioning_factor_; }
  bool weightedPriorityHealth() const override { return weighted_priority_health_; }

  static PrioritySet::UpdateHostsParams
  updateHostsParams(HostVectorConstSharedPtr hosts,
                    HostsPerLocalityConstSharedPtr hosts_per_locality,
                    HealthyHostVectorConstSharedPtr healthy_hosts,
                    HostsPerLocalityConstSharedPtr healthy_hosts_per_locality,
                    DegradedHostVectorConstSharedPtr degraded_hosts,
                    HostsPerLocalityConstSharedPtr degraded_hosts_per_locality,
                    ExcludedHostVectorConstSharedPtr excluded_hosts,
                    HostsPerLocalityConstSharedPtr excluded_hosts_per_locality);
  static PrioritySet::UpdateHostsParams updateHostsParams(const HostSet& host_set);
  static PrioritySet::UpdateHostsParams
  partitionHosts(HostVectorConstSharedPtr hosts, HostsPerLocalityConstSharedPtr hosts_per_locality);

  virtual void updateHosts(PrioritySet::UpdateHostsParams&& update_hosts_params,
                           LocalityWeightsConstSharedPtr locality_weights,
                           const HostVector& hosts_added, const HostVector& hosts_removed,
                           std::optional<bool> weighted_priority_health = std::nullopt,
                           std::optional<uint32_t> overprovisioning_factor = std::nullopt);

  // Returns update params that carry only `snapshot`, for a host set to adopt.
  static PrioritySet::UpdateHostsParams
  snapshotUpdateHostsParams(HostSetSnapshotConstSharedPtr snapshot);

  // Whether `host`'s health flags place it in the excluded view, as partitionHosts() decides.
  static bool excludedByHealthFlags(const Host& host);

protected:
  virtual void runUpdateCallbacks(const HostVector& hosts_added, const HostVector& hosts_removed) {
    member_update_cb_helper_.runCallbacks(priority_, hosts_added, hosts_removed);
  }

private:
  const uint32_t priority_;
  uint32_t overprovisioning_factor_;
  bool weighted_priority_health_;
  HostVectorConstSharedPtr hosts_;
  HealthyHostVectorConstSharedPtr healthy_hosts_;
  DegradedHostVectorConstSharedPtr degraded_hosts_;
  ExcludedHostVectorConstSharedPtr excluded_hosts_;
  HostsPerLocalityConstSharedPtr hosts_per_locality_{HostsPerLocalityImpl::empty()};
  HostsPerLocalityConstSharedPtr healthy_hosts_per_locality_{HostsPerLocalityImpl::empty()};
  HostsPerLocalityConstSharedPtr degraded_hosts_per_locality_{HostsPerLocalityImpl::empty()};
  HostsPerLocalityConstSharedPtr excluded_hosts_per_locality_{HostsPerLocalityImpl::empty()};
  // TODO(mattklein123): Remove mutable.
  mutable Common::CallbackManager<void, uint32_t, const HostVector&, const HostVector&>
      member_update_cb_helper_;
  // Locality weights.
  LocalityWeightsConstSharedPtr locality_weights_;
};

using HostSetImplPtr = std::unique_ptr<HostSetImpl>;
// Creates a host set of a cluster-specific type.
using HostSetFactory = HostSetImplPtr (*)(uint32_t priority,
                                          std::optional<bool> weighted_priority_health,
                                          std::optional<uint32_t> overprovisioning_factor);

/**
 * A host set's hosts in a form other than flat vectors, produced by a host set created through a
 * HostSetFactory and adopted by the host sets the same factory creates on workers. It is published
 * once on the main thread and read concurrently on every worker, so it must be immutable.
 */
class HostSetSnapshot {
public:
  virtual ~HostSetSnapshot() = default;
};

/**
 * A class for management of the set of hosts in a given cluster.
 */
class PrioritySetImpl : public PrioritySet {
public:
  PrioritySetImpl() = default;
  // From PrioritySet
  ABSL_MUST_USE_RESULT Common::CallbackHandlePtr
  addMemberUpdateCb(MemberUpdateCb callback) const override {
    return member_update_cb_helper_.add(callback);
  }
  ABSL_MUST_USE_RESULT Common::CallbackHandlePtr
  addPriorityUpdateCb(PriorityUpdateCb callback) const override {
    return priority_update_cb_helper_.add(callback);
  }
  const std::vector<std::unique_ptr<HostSet>>& hostSetsPerPriority() const override {
    return host_sets_;
  }
  // Get the host set for this priority level, creating it if necessary.
  const HostSet& getOrCreateHostSet(uint32_t priority,
                                    std::optional<bool> weighted_priority_health = std::nullopt,
                                    std::optional<uint32_t> overprovisioning_factor = std::nullopt);

  void updateHosts(uint32_t priority, UpdateHostsParams&& update_hosts_params,
                   LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
                   const HostVector& hosts_removed,
                   std::optional<bool> weighted_priority_health = std::nullopt,
                   std::optional<uint32_t> overprovisioning_factor = std::nullopt,
                   HostLookupMapConstSharedPtr cross_priority_host_map = nullptr) override;

  void batchHostUpdate(BatchUpdateCb& callback) override;

  bool batchUpdateActive() const override { return batch_update_; }

  HostLookupMapConstSharedPtr crossPriorityHostMap() const override {
    return cross_priority_host_map_;
  }

  // Creates every host set with `factory`. Must be called before any host set exists, since other
  // components may hold references to host sets.
  void setHostSetFactory(HostSetFactory factory);
  HostSetFactory hostSetFactory() const { return host_set_factory_; }

protected:
  // Allows subclasses of PrioritySetImpl to create their own type of HostSetImpl.
  virtual HostSetImplPtr createHostSet(uint32_t priority,
                                       std::optional<bool> weighted_priority_health,
                                       std::optional<uint32_t> overprovisioning_factor);

  virtual void runUpdateCallbacks(const HostVector& hosts_added, const HostVector& hosts_removed) {
    member_update_cb_helper_.runCallbacks(hosts_added, hosts_removed);
  }
  virtual void runReferenceUpdateCallbacks(uint32_t priority, const HostVector& hosts_added,
                                           const HostVector& hosts_removed) {
    priority_update_cb_helper_.runCallbacks(priority, hosts_added, hosts_removed);
  }
  // This vector will generally have at least one member, for priority level 0.
  // It will expand as host sets are added but currently does not shrink to
  // avoid any potential lifetime issues.
  std::vector<std::unique_ptr<HostSet>> host_sets_;

  // Read only all host map for fast host searching. This will never be null.
  mutable HostLookupMapConstSharedPtr cross_priority_host_map_{
      std::make_shared<FlatHostLookupMap>(std::make_shared<HostMap>())};

private:
  // This is a matching vector to store the callback handles for host_sets_. It is kept separately
  // because host_sets_ is directly returned so we avoid translation.
  std::vector<Common::CallbackHandlePtr> host_sets_priority_update_cbs_;
  // TODO(mattklein123): Remove mutable.
  mutable Common::CallbackManager<void, const HostVector&, const HostVector&>
      member_update_cb_helper_;
  mutable Common::CallbackManager<void, uint32_t, const HostVector&, const HostVector&>
      priority_update_cb_helper_;
  HostSetFactory host_set_factory_{};
  bool batch_update_ : 1 = false;

  // Helper class to maintain state as we perform multiple host updates. Keeps track of all hosts
  // that have been added/removed throughout the batch update, and ensures that we properly manage
  // the batch_update_ flag.
  class BatchUpdateScope : public HostUpdateCb {
  public:
    explicit BatchUpdateScope(PrioritySetImpl& parent) : parent_(parent) {
      ASSERT(!parent_.batch_update_);
      parent_.batch_update_ = true;
    }
    ~BatchUpdateScope() override { parent_.batch_update_ = false; }

    void updateHosts(uint32_t priority, PrioritySet::UpdateHostsParams&& update_hosts_params,
                     LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
                     const HostVector& hosts_removed, std::optional<bool> weighted_priority_health,
                     std::optional<uint32_t> overprovisioning_factor,
                     HostLookupMapConstSharedPtr cross_priority_host_map = nullptr) override;

    bool hasUpdates() const { return !priorities_.empty(); }

    absl::node_hash_set<HostSharedPtr> all_hosts_added_;
    absl::node_hash_set<HostSharedPtr> all_hosts_removed_;

  private:
    PrioritySetImpl& parent_;
    absl::node_hash_set<uint32_t> priorities_;
  };
};

/**
 * Specialized PrioritySetImpl designed for the main thread. It will update and maintain the read
 * only cross priority host map when the host set changes.
 */
class MainPrioritySetImpl : public PrioritySetImpl, public Logger::Loggable<Logger::Id::upstream> {
public:
  // PrioritySet
  void updateHosts(uint32_t priority, UpdateHostsParams&& update_hosts_params,
                   LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
                   const HostVector& hosts_removed,
                   std::optional<bool> weighted_priority_health = std::nullopt,
                   std::optional<uint32_t> overprovisioning_factor = std::nullopt,
                   HostLookupMapConstSharedPtr cross_priority_host_map = nullptr) override;
  void batchHostUpdate(BatchUpdateCb& callback) override;
  HostLookupMapConstSharedPtr crossPriorityHostMap() const override;

  /**
   * Backs the cross priority host map with a PersistentHostMap instead of the default flat HostMap,
   * so that a host update costs O(log N) rather than an O(N) copy of the map. Hosts are not carried
   * over from the flat map, so this is only honored before any host has been added.
   */
  void usePersistentCrossPriorityHostMap();

protected:
  void updateCrossPriorityHostMap(uint32_t priority, const HostVector& hosts_added,
                                  const HostVector& hosts_removed);

  // Flat backing of the cross priority host map. The read only map will never be null and is
  // published through cross_priority_host_map_ when it is next read.
  mutable HostMapConstSharedPtr const_cross_priority_host_map_{std::make_shared<HostMap>()};
  mutable HostMapSharedPtr mutable_cross_priority_host_map_;

private:
  // Persistent backing of the cross priority host map, used after
  // usePersistentCrossPriorityHostMap() is called. A snapshot is published on every update.
  PersistentHostMap persistent_cross_priority_host_map_;
  // Hosts added during an active batch update whose address was still owned by another priority at
  // the time of the add. Promoted into the map if that priority removes its host later in the
  // batch.
  HostMap pending_cross_priority_hosts_added_;
  bool use_persistent_cross_priority_host_map_{false};
};

/**
 * Implementation of ClusterInfo that reads from JSON.
 */
class ClusterInfoImpl : public ClusterInfo,
                        public Event::DispatcherThreadDeletable,
                        protected Logger::Loggable<Logger::Id::upstream> {
public:
  using HttpProtocolOptionsConfigImpl =
      Envoy::Extensions::Upstreams::Http::ProtocolOptionsConfigImpl;
  using TcpProtocolOptionsConfigImpl = Envoy::Extensions::Upstreams::Tcp::ProtocolOptionsConfigImpl;
  static absl::StatusOr<std::unique_ptr<ClusterInfoImpl>>
  create(Init::Manager& info, Server::Configuration::ServerFactoryContext& server_context,
         const envoy::config::cluster::v3::Cluster& config,
         const std::optional<envoy::config::core::v3::BindConfig>& bind_config,
         Runtime::Loader& runtime, TransportSocketMatcherPtr&& socket_matcher,
         Stats::ScopeSharedPtr&& stats_scope, bool added_via_api,
         Server::Configuration::TransportSocketFactoryContext&);

  static DeferredCreationCompatibleClusterTrafficStats
  generateStats(Stats::ScopeSharedPtr scope, const ClusterTrafficStatNames& cluster_stat_names,
                bool defer_creation);
  static ClusterLoadReportStats
  generateLoadReportStats(Stats::Scope& scope, const ClusterLoadReportStatNames& stat_names);
  static ClusterCircuitBreakersStats
  generateCircuitBreakersStats(Stats::Scope& scope, Stats::StatName prefix, bool track_remaining,
                               const ClusterCircuitBreakersStatNames& stat_names);
  static ClusterRequestResponseSizeStats
  generateRequestResponseSizeStats(Stats::Scope&,
                                   const ClusterRequestResponseSizeStatNames& stat_names);
  static ClusterTimeoutBudgetStats
  generateTimeoutBudgetStats(Stats::Scope&, const ClusterTimeoutBudgetStatNames& stat_names);

  // Upstream::ClusterInfo
  bool addedViaApi() const override { return added_via_api_; }
  OptRef<const LoadBalancerConfig> loadBalancerConfig() const override {
    return makeOptRefFromPtr<const LoadBalancerConfig>(load_balancer_config_.get());
  }
  TypedLoadBalancerFactory& loadBalancerFactory() const override {
    ASSERT(load_balancer_factory_ != nullptr, "null load balancer factory");
    return *load_balancer_factory_;
  }
  const envoy::config::cluster::v3::Cluster::CommonLbConfig& lbConfig() const override {
    return *common_lb_config_;
  }
  std::chrono::milliseconds connectTimeout() const override { return connect_timeout_; }

  // `OptionalTimeouts` manages various `optional` values. We pack them in a separate data
  // structure for memory efficiency -- avoiding overhead of `std::optional` per variable, and
  // avoiding overhead of storing unset timeouts.
  enum class OptionalTimeoutNames {
    IdleTimeout = 0,
    TcpPoolIdleTimeout,
    MaxConnectionDuration,
    PendingRqTimeout
  };
  using OptionalTimeouts = PackedStruct<std::chrono::milliseconds, 4, OptionalTimeoutNames>;

  const std::optional<std::chrono::milliseconds> idleTimeout() const override {
    auto timeout = optional_timeouts_.get<OptionalTimeoutNames::IdleTimeout>();
    if (timeout.has_value()) {
      return *timeout;
    }
    return std::nullopt;
  }
  const std::optional<std::chrono::milliseconds> tcpPoolIdleTimeout() const override {
    auto timeout = optional_timeouts_.get<OptionalTimeoutNames::TcpPoolIdleTimeout>();
    if (timeout.has_value()) {
      return *timeout;
    }
    return std::nullopt;
  }
  const std::optional<std::chrono::milliseconds> maxConnectionDuration() const override {
    auto timeout = optional_timeouts_.get<OptionalTimeoutNames::MaxConnectionDuration>();
    if (timeout.has_value()) {
      return *timeout;
    }
    return std::nullopt;
  }
  const std::optional<std::chrono::milliseconds> pendingRqTimeout() const override {
    auto timeout = optional_timeouts_.get<OptionalTimeoutNames::PendingRqTimeout>();
    if (timeout.has_value()) {
      return *timeout;
    }
    return std::nullopt;
  }

  float perUpstreamPreconnectRatio() const override { return per_upstream_preconnect_ratio_; }
  float peekaheadRatio() const override { return peekahead_ratio_; }
  bool shouldPreconnect(const Host& host) const override;
  uint32_t perConnectionBufferLimitBytes() const override {
    return per_connection_buffer_limit_bytes_;
  }
  std::chrono::milliseconds perConnectionBufferHighWatermarkTimeout() const override {
    return buffer_high_watermark_timeout_;
  }
  uint64_t features() const override { return features_; }
  const HttpProtocolOptionsConfig& httpProtocolOptions() const override {
    return *http_protocol_options_;
  }
  absl::Status configureLbPolicies(const envoy::config::cluster::v3::Cluster& config,
                                   Server::Configuration::UpstreamFactoryContext& context);
  ProtocolOptionsConfigConstSharedPtr
  extensionProtocolOptions(const std::string& name) const override;
  OptRef<const Http::ClientCodecFactory> upstreamHttpClientCodecFactory() const override {
    return makeOptRefFromPtr(upstream_client_codec_factory_);
  }
  envoy::config::cluster::v3::Cluster::DiscoveryType type() const override { return type_; }

  OptRef<const envoy::config::cluster::v3::Cluster::CustomClusterType>
  clusterType() const override {
    if (cluster_type_ == nullptr) {
      return std::nullopt;
    }
    return *cluster_type_;
  }
  OptRef<const envoy::config::core::v3::TypedExtensionConfig> upstreamConfig() const override {
    if (upstream_config_ == nullptr) {
      return std::nullopt;
    }
    return *upstream_config_;
  }
  bool maintenanceMode() const override;
  uint32_t maxRequestsPerConnection() const override { return max_requests_per_connection_; }
  uint32_t maxResponseHeadersCount() const override { return max_response_headers_count_; }
  std::optional<uint16_t> maxResponseHeadersKb() const override { return max_response_headers_kb_; }
  const std::string& name() const override { return name_; }
  const std::string& observabilityName() const override {
    if (observability_name_ != nullptr) {
      return *observability_name_;
    }
    return name_;
  }
  ResourceManager& resourceManager(ResourcePriority priority) const override;
  TransportSocketMatcher& transportSocketMatcher() const override { return *socket_matcher_; }
  DeferredCreationCompatibleClusterTrafficStats& trafficStats() const override {
    return traffic_stats_;
  }
  ClusterConfigUpdateStats& configUpdateStats() const override { return config_update_stats_; }
  ClusterLbStats& lbStats() const override { return lb_stats_; }
  ClusterEndpointStats& endpointStats() const override { return endpoint_stats_; }
  Stats::Scope& statsScope() const override { return *stats_scope_; }

  ClusterRequestResponseSizeStatsOptRef requestResponseSizeStats() const override {
    if (optional_cluster_stats_ == nullptr ||
        optional_cluster_stats_->request_response_size_stats_ == nullptr) {
      return std::nullopt;
    }

    return *optional_cluster_stats_->request_response_size_stats_;
  }

  ClusterLoadReportStats& loadReportStats() const override { return load_report_stats_; }

  HostLoadUpdates& hostLoadUpdates() const override { return host_load_updates_; }

  ClusterTimeoutBudgetStatsOptRef timeoutBudgetStats() const override {
    if (optional_cluster_stats_ == nullptr ||
        optional_cluster_stats_->timeout_budget_stats_ == nullptr) {
      return std::nullopt;
    }

    return *optional_cluster_stats_->timeout_budget_stats_;
  }

  bool perEndpointStatsEnabled() const override { return per_endpoint_stats_; }

  UpstreamLocalAddressSelectorConstSharedPtr getUpstreamLocalAddressSelector() const override {
    return upstream_local_address_selector_;
  }
  using DefaultMetadata = ConstSingleton<envoy::config::core::v3::Metadata>;
  const envoy::config::core::v3::Metadata& metadata() const override {
    if (metadata_ != nullptr) {
      return *metadata_;
    }
    return DefaultMetadata::get();
  }
  using ClusterTypedMetadata = Envoy::Config::TypedMetadataImpl<ClusterTypedMetadataFactory>;
  const Envoy::Config::TypedMetadata& typedMetadata() const override {
    if (typed_metadata_ != nullptr) {
      return *typed_metadata_;
    }
    CONSTRUCT_ON_FIRST_USE(ClusterTypedMetadata, DefaultMetadata::get());
  }

  OptRef<const PendingRqQueuePolicy> pendingRqQueuePolicy() const override {
    if (pending_rq_queue_policy_ == nullptr) {
      return std::nullopt;
    }
    return *pending_rq_queue_policy_;
  }

  bool drainConnectionsOnHostRemoval() const override { return drain_connections_on_host_removal_; }
  bool gracefulHostRemoval() const override { return graceful_host_removal_; }
  bool connectionPoolPerDownstreamConnection() const override {
    return connection_pool_per_downstream_connection_;
  }
  bool warmHosts() const override { return warm_hosts_; }
  bool waitForWarmOnInit() const override { return wait_for_warm_on_init_; }
  bool setLocalInterfaceNameOnUpstreamConnections() const override {
    return set_local_interface_name_on_upstream_connections_;
  }
  const std::string& edsServiceName() const override {
    return eds_service_name_ != nullptr ? *eds_service_name_ : EMPTY_STRING;
  }

  void createNetworkFilterChain(Network::Connection&) const override;
  std::vector<Http::Protocol>
  upstreamHttpProtocol(std::optional<Http::Protocol> downstream_protocol) const override;

  // Http::FilterChainFactory
  bool createFilterChain(Http::FilterChainFactoryCallbacks& callbacks) const override {
    if (http_filter_factories_.empty()) {
      return false;
    }

    Http::FilterChainUtility::createFilterChainForFactories(callbacks, http_filter_factories_);
    return true;
  }
  bool createUpgradeFilterChain(absl::string_view, const UpgradeMap*,
                                Http::FilterChainFactoryCallbacks&) const override {
    // Upgrade filter chains not yet supported for upstream HTTP filters.
    return false;
  }

  Http::Http1::CodecStats& http1CodecStats() const override;
  Http::Http2::CodecStats& http2CodecStats() const override;
  Http::Http3::CodecStats& http3CodecStats() const override;
  Http::ClientHeaderValidatorPtr makeHeaderValidator(Http::Protocol protocol) const override;

  std::optional<bool> processHttpForOutlierDetection(Http::ResponseHeaderMap&) const override;

  OptRef<const envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig>
  happyEyeballsConfig() const override {
    if (happy_eyeballs_config_ == nullptr) {
      return std::nullopt;
    }
    return *happy_eyeballs_config_;
  }

  OptRef<const Envoy::Orca::LrsReportMetricNames> lrsReportMetricNames() const override {
    if (lrs_report_metric_names_ == nullptr) {
      return std::nullopt;
    }
    return *lrs_report_metric_names_;
  }

protected:
  ClusterInfoImpl(Init::Manager& info, Server::Configuration::ServerFactoryContext& server_context,
                  const envoy::config::cluster::v3::Cluster& config,
                  const std::optional<envoy::config::core::v3::BindConfig>& bind_config,
                  Runtime::Loader& runtime, TransportSocketMatcherPtr&& socket_matcher,
                  Stats::ScopeSharedPtr&& stats_scope, bool added_via_api,
                  Server::Configuration::TransportSocketFactoryContext& context,
                  absl::Status& creation_status);

  // Gets the retry budget percent/concurrency from the circuit breaker thresholds. If the retry
  // budget message is specified, defaults will be filled in if either params are unspecified.
  static std::tuple<std::optional<double>, std::optional<uint64_t>, std::optional<uint32_t>>
  getRetryBudgetParams(const envoy::config::cluster::v3::CircuitBreakers::Thresholds& thresholds);

private:
  std::shared_ptr<UpstreamNetworkFilterConfigProviderManager>
  createSingletonUpstreamNetworkFilterConfigProviderManager(
      Server::Configuration::ServerFactoryContext& context);

  struct ResourceManagers {
    ResourceManagers(const envoy::config::cluster::v3::Cluster& config, Runtime::Loader& runtime,
                     const std::string& cluster_name, Stats::Scope& stats_scope,
                     const ClusterCircuitBreakersStatNames& circuit_breakers_stat_names,
                     Event::Dispatcher& dispatcher);
    absl::StatusOr<ResourceManagerImplPtr>
    load(const envoy::config::cluster::v3::Cluster& config, Runtime::Loader& runtime,
         const std::string& cluster_name, Stats::Scope& stats_scope,
         const envoy::config::core::v3::RoutingPriority& priority);

    using Managers = std::array<ResourceManagerImplPtr, NumResourcePriorities>;

    Managers managers_;
    const ClusterCircuitBreakersStatNames& circuit_breakers_stat_names_;
    Event::Dispatcher& dispatcher_;
  };

  struct OptionalClusterStats {
    OptionalClusterStats(const envoy::config::cluster::v3::Cluster& config,
                         Stats::Scope& stats_scope, const ClusterManager& manager);
    const ClusterTimeoutBudgetStatsPtr timeout_budget_stats_;
    const ClusterRequestResponseSizeStatsPtr request_response_size_stats_;
  };

#ifdef ENVOY_ENABLE_UHV
  ::Envoy::Http::HeaderValidatorStats& getHeaderValidatorStats(Http::Protocol protocol) const;
#endif

  const Runtime::Loader& runtime_;
  const std::string name_;
  const std::unique_ptr<const std::string> observability_name_;
  const std::unique_ptr<const std::string> eds_service_name_;
  const absl::flat_hash_map<std::string, ProtocolOptionsConfigConstSharedPtr>
      extension_protocol_options_;
  // Per-cluster upstream (client) codec factory, recovered from extension_protocol_options_ (an
  // options entry that also implements the factory interface). Lifetime is pinned by
  // extension_protocol_options_; upstreamHttpClientCodecFactory() returns a view into it.
  const Http::ClientCodecFactory* upstream_client_codec_factory_;
  const std::shared_ptr<const HttpProtocolOptionsConfigImpl> http_protocol_options_;
  const std::shared_ptr<const TcpProtocolOptionsConfigImpl> tcp_protocol_options_;
  const uint32_t max_requests_per_connection_;
  const std::chrono::milliseconds connect_timeout_;
  OptionalTimeouts optional_timeouts_;
  const float per_upstream_preconnect_ratio_;
  const float peekahead_ratio_;
  const std::unique_ptr<const Matchers::MetadataMatcher> preconnect_enabled_matcher_;
  TransportSocketMatcherPtr socket_matcher_;
  Stats::ScopeSharedPtr stats_scope_;
  mutable DeferredCreationCompatibleClusterTrafficStats traffic_stats_;
  mutable ClusterConfigUpdateStats config_update_stats_;
  mutable ClusterLbStats lb_stats_;
  mutable ClusterEndpointStats endpoint_stats_;
  Stats::IsolatedStoreImpl load_report_stats_store_;
  mutable ClusterLoadReportStats load_report_stats_;
  mutable HostLoadUpdates host_load_updates_;
  const std::unique_ptr<OptionalClusterStats> optional_cluster_stats_;
  const uint64_t features_;
  mutable ResourceManagers resource_managers_;
  const std::string maintenance_mode_runtime_key_;
  const UpstreamLocalAddressSelectorConstSharedPtr upstream_local_address_selector_;
  const std::unique_ptr<const envoy::config::core::v3::TypedExtensionConfig> upstream_config_;
  const std::unique_ptr<const envoy::config::core::v3::Metadata> metadata_;
  const std::unique_ptr<ClusterTypedMetadata> typed_metadata_;
  std::unique_ptr<const PendingRqQueuePolicy> pending_rq_queue_policy_;
  LoadBalancerConfigPtr load_balancer_config_;
  TypedLoadBalancerFactory* load_balancer_factory_ = nullptr;
  const std::shared_ptr<const envoy::config::cluster::v3::Cluster::CommonLbConfig>
      common_lb_config_;
  const std::unique_ptr<const envoy::config::cluster::v3::Cluster::CustomClusterType> cluster_type_;
  // TODO(ohadvano): http_filter_config_provider_manager_ and
  // network_filter_config_provider_manager_ should be maintained in the ClusterManager object as
  // a singleton. This is currently not possible due to circular dependency (filter config
  // provider manager depends on the ClusterManager object). The circular dependency can be
  // resolved when the following issue is resolved:
  // https://github.com/envoyproxy/envoy/issues/26653.
  std::shared_ptr<Http::UpstreamFilterConfigProviderManager> http_filter_config_provider_manager_;
  std::shared_ptr<UpstreamNetworkFilterConfigProviderManager>
      network_filter_config_provider_manager_;
  Filter::NetworkFilterFactoriesList filter_factories_;
  Http::FilterChainUtility::FilterFactoriesList http_filter_factories_;
  mutable Http::Http1::CodecStats::AtomicPtr http1_codec_stats_;
  mutable Http::Http2::CodecStats::AtomicPtr http2_codec_stats_;
  mutable Http::Http3::CodecStats::AtomicPtr http3_codec_stats_;
  // Factory context for upstream network and HTTP filters, scoped to stats_scope_
  // ("cluster.<name>.").
  UpstreamFactoryContextImpl upstream_context_;
  const std::unique_ptr<
      const envoy::config::cluster::v3::UpstreamConnectionOptions::HappyEyeballsConfig>
      happy_eyeballs_config_;
  const std::unique_ptr<const Envoy::Orca::LrsReportMetricNames> lrs_report_metric_names_;
  const std::vector<Router::ShadowPolicyPtr> shadow_policies_;

  // Keep small values like bools and enums at the end of the class to reduce
  // overhead via alignment
  const uint32_t per_connection_buffer_limit_bytes_;
  const std::chrono::milliseconds buffer_high_watermark_timeout_;
  const uint32_t max_response_headers_count_;
  const std::optional<uint16_t> max_response_headers_kb_;
  const envoy::config::cluster::v3::Cluster::DiscoveryType type_;
  const bool drain_connections_on_host_removal_ : 1;
  const bool graceful_host_removal_ : 1;
  const bool connection_pool_per_downstream_connection_ : 1;
  const bool warm_hosts_ : 1;
  const bool wait_for_warm_on_init_ : 1;
  const bool set_local_interface_name_on_upstream_connections_ : 1;
  const bool added_via_api_ : 1;
  const bool per_endpoint_stats_ : 1;
};

/**
 * Function that creates a Network::UpstreamTransportSocketFactoryPtr
 * given a cluster configuration and transport socket factory
 * context.
 */
absl::StatusOr<Network::UpstreamTransportSocketFactoryPtr>
createTransportSocketFactory(const envoy::config::cluster::v3::Cluster& config,
                             Server::Configuration::TransportSocketFactoryContext& factory_context);

/**
 * Base class all primary clusters.
 */
class ClusterImplBase : public Cluster, protected Logger::Loggable<Logger::Id::upstream> {

public:
  // Upstream::Cluster
  PrioritySet& prioritySet() override { return priority_set_; }
  const PrioritySet& prioritySet() const override { return priority_set_; }

  /**
   * Optionally set the health checker for the primary cluster. This is done after cluster
   * creation since the health checker assumes that the cluster has already been fully initialized
   * so there is a cyclic dependency. However we want the cluster to own the health checker.
   */
  void setHealthChecker(const HealthCheckerSharedPtr& health_checker);

  /**
   * Optionally set the outlier detector for the primary cluster. Done for the same reason as
   * documented in setHealthChecker().
   */
  void setOutlierDetector(const Outlier::DetectorSharedPtr& outlier_detector);

  /**
   * Wrapper around Network::Address::resolveProtoAddress() that provides improved error message
   * based on the cluster's type.
   * @param address supplies the address proto to resolve.
   * @return Network::Address::InstanceConstSharedPtr the resolved address.
   */
  absl::StatusOr<const Network::Address::InstanceConstSharedPtr>
  resolveProtoAddress(const envoy::config::core::v3::Address& address);

  // Partitions the provided list of hosts into three new lists containing the healthy, degraded
  // and excluded hosts respectively.
  static std::tuple<HealthyHostVectorConstSharedPtr, DegradedHostVectorConstSharedPtr,
                    ExcludedHostVectorConstSharedPtr>
  partitionHostList(const HostVector& hosts);

  // Partitions the provided list of hosts per locality into three new lists containing the
  // healthy, degraded and excluded hosts respectively.
  static std::tuple<HostsPerLocalityConstSharedPtr, HostsPerLocalityConstSharedPtr,
                    HostsPerLocalityConstSharedPtr>
  partitionHostsPerLocality(const HostsPerLocality& hosts);
  Config::ConstMetadataSharedPoolSharedPtr constMetadataSharedPool() {
    return const_metadata_shared_pool_;
  }

  ConstLocalitySharedPoolSharedPtr constLocalitySharedPool() const {
    return const_locality_shared_pool_;
  }

  // Upstream::Cluster
  HealthChecker* healthChecker() override { return health_checker_.get(); }
  ClusterInfoConstSharedPtr info() const override { return info_; }
  Outlier::Detector* outlierDetector() override { return outlier_detector_.get(); }
  const Outlier::Detector* outlierDetector() const override { return outlier_detector_.get(); }
  void initialize(std::function<absl::Status()> callback) override;
  UnitFloat dropOverload() const override { return drop_overload_; }
  const std::string& dropCategory() const override { return drop_category_; }
  void setDropOverload(UnitFloat drop_overload) override { drop_overload_ = drop_overload; }
  void setDropCategory(absl::string_view drop_category) override { drop_category_ = drop_category; }

protected:
  // `host_set_factory`, if set, creates every host set of this cluster and of its worker copies.
  ClusterImplBase(const envoy::config::cluster::v3::Cluster& cluster,
                  ClusterFactoryContext& cluster_context, absl::Status& creation_status,
                  HostSetFactory host_set_factory = nullptr);

  /**
   * Overridden by every concrete cluster. The cluster should do whatever pre-init is needed.
   * E.g., query DNS, contact EDS, etc.
   */
  virtual void startPreInit() PURE;

  /**
   * Called by every concrete cluster when pre-init is complete. At this point,
   * shared init starts init_manager_ initialization and determines if there
   * is an initial health check pass needed, etc.
   */
  void onPreInitComplete();

  /**
   * Called by every concrete cluster after all targets registered at init manager are
   * initialized. At this point, shared init takes over and determines if there is an initial
   * health check pass needed, etc.
   */
  void onInitDone();

  virtual void reloadHealthyHostsHelper(const HostSharedPtr& host);

  absl::Status parseDropOverloadConfig(
      const envoy::config::endpoint::v3::ClusterLoadAssignment& cluster_load_assignment);

  // This init manager is shared via TransportSocketFactoryContext. The initialization targets
  // that register with this init manager are expected to be for implementations of SdsApi (see
  // SdsApi::init_target_).
  Init::ManagerImpl init_manager_;

  // Once all targets are initialized (i.e. once all dynamic secrets are loaded), this watcher
  // calls onInitDone() above.
  Init::WatcherImpl init_watcher_;

  Runtime::Loader& runtime_;
  ClusterInfoConstSharedPtr info_; // This cluster info stores the stats scope so it must be
                                   // initialized first and destroyed last.
  HealthCheckerSharedPtr health_checker_;
  Outlier::DetectorSharedPtr outlier_detector_;

  Server::Configuration::TransportSocketFactoryContextImplPtr transport_factory_context_;

protected:
  Random::RandomGenerator& random_;
  MainPrioritySetImpl priority_set_;

  absl::Status validateEndpoints(
      absl::Span<const envoy::config::endpoint::v3::LocalityLbEndpoints* const> endpoints,
      OptRef<const PriorityState> priorities) const;

private:
  static const absl::string_view DoNotValidateAlpnRuntimeKey;
  static const absl::string_view DropOverloadRuntimeKey;

  void finishInitialization();
  void reloadHealthyHosts(const HostSharedPtr& host);
  void updateMembershipStats();

  std::function<absl::Status()> initialization_complete_callback_;
  uint64_t pending_initialize_health_checks_{};
  Config::ConstMetadataSharedPoolSharedPtr const_metadata_shared_pool_;
  ConstLocalitySharedPoolSharedPtr const_locality_shared_pool_;
  Common::CallbackHandlePtr priority_update_cb_;
  std::string drop_category_;
  UnitFloat drop_overload_{0};
  bool initialization_started_{};
  const bool local_cluster_;
  static constexpr int kDropOverloadSize = 1;
};

using ClusterImplBaseSharedPtr = std::shared_ptr<ClusterImplBase>;

/**
 * Manages PriorityState of a cluster. PriorityState is a per-priority binding of a set of hosts
 * with its corresponding locality weight map. This is useful to store priorities/hosts/localities
 * before updating the cluster priority set.
 */
class PriorityStateManager : protected Logger::Loggable<Logger::Id::upstream> {
public:
  PriorityStateManager(ClusterImplBase& cluster, const LocalInfo::LocalInfo& local_info,
                       PrioritySet::HostUpdateCb* update_cb);

  // Initializes the PriorityState vector based on the priority specified in locality_lb_endpoint.
  void initializePriorityFor(
      const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint);

  // Registers a host based on its address to the PriorityState based on the specified priority
  // (the priority is specified by locality_lb_endpoint.priority()).
  //
  // The specified health_checker_flag is used to set the registered-host's health-flag when the
  // lb_endpoint health status is unhealthy, draining or timeout.
  void registerHostForPriority(
      const std::string& hostname, Network::Address::InstanceConstSharedPtr address,
      const HostDescription::AddressVector& address_list,
      const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint,
      const envoy::config::endpoint::v3::LbEndpoint& lb_endpoint);

  void registerHostForPriority(
      const HostSharedPtr& host,
      const envoy::config::endpoint::v3::LocalityLbEndpoints& locality_lb_endpoint);

  void updateClusterPrioritySet(const uint32_t priority, HostVectorSharedPtr&& current_hosts,
                                const std::optional<HostVector>& hosts_added,
                                const std::optional<HostVector>& hosts_removed,
                                const std::optional<Upstream::Host::HealthFlag> health_checker_flag,
                                std::optional<bool> weighted_priority_health = std::nullopt,
                                std::optional<uint32_t> overprovisioning_factor = std::nullopt);

  // Returns the saved priority state.
  PriorityState& priorityState() { return priority_state_; }

private:
  ClusterImplBase& parent_;
  PriorityState priority_state_;
  const envoy::config::core::v3::Node& local_info_node_;
  PrioritySet::HostUpdateCb* update_cb_;
};

using PriorityStateManagerPtr = std::unique_ptr<PriorityStateManager>;

/**
 * Base for all dynamic cluster types.
 */
class BaseDynamicClusterImpl : public ClusterImplBase {
protected:
  using ClusterImplBase::ClusterImplBase;

  /**
   * Updates the host list of a single priority by reconciling the list of new hosts
   * with existing hosts.
   *
   * @param new_hosts the full lists of hosts in the new configuration.
   * @param current_priority_hosts the full lists of hosts for the priority to be updated. The
   * list will be modified to contain the updated list of hosts.
   * @param hosts_added_to_current_priority will be populated with hosts added to the priority.
   * @param hosts_removed_from_current_priority will be populated with hosts removed from the
   * priority.
   * @param host_lookup returns the known host for a host address string across all priorities
   * prior to this host update, or nullptr if there is none.
   * @param all_new_hosts addresses of all hosts in the new configuration across all priorities.
   * @return whether the hosts for the priority changed.
   */
  bool updateDynamicHostList(const HostVector& new_hosts, HostVector& current_priority_hosts,
                             HostVector& hosts_added_to_current_priority,
                             HostVector& hosts_removed_from_current_priority,
                             absl::FunctionRef<HostSharedPtr(const std::string&)> host_lookup,
                             const absl::flat_hash_set<std::string>& all_new_hosts);
};

/**
 * Utility function to get Dns from cluster/enum.
 */
Network::DnsLookupFamily
getDnsLookupFamilyFromCluster(const envoy::config::cluster::v3::Cluster& cluster);

/**
 * Utility function to report upstream cx destroy metrics
 */
void reportUpstreamCxDestroy(const Upstream::HostDescriptionConstSharedPtr& host,
                             Network::ConnectionEvent event);

/**
 * Utility function to report upstream cx destroy active request metrics
 */
void reportUpstreamCxDestroyActiveRequest(const Upstream::HostDescriptionConstSharedPtr& host,
                                          Network::ConnectionEvent event);

/**
 * Utility function to resolve health check address.
 */
Network::Address::InstanceConstSharedPtr resolveHealthCheckAddress(
    const envoy::config::endpoint::v3::Endpoint::HealthCheckConfig& health_check_config,
    Network::Address::InstanceConstSharedPtr host_address);

} // namespace Upstream
} // namespace Envoy
