#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/access_log/access_log.h"
#include "envoy/common/random_generator.h"
#include "envoy/event/timer.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"
#include "envoy/http/codec.h"
#include "envoy/http/header_evaluator.h"
#include "envoy/http/request_id_extension.h"
#include "envoy/network/connection.h"
#include "envoy/network/drain_decision.h"
#include "envoy/network/filter.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/filter_config.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stats/timespan.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/upstream.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/formatter/substitution_format_string.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/network/cidr_range.h"
#include "source/common/network/drain_close_util.h"
#include "source/common/network/filter_impl.h"
#include "source/common/network/hash_policy.h"
#include "source/common/network/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tcp_proxy/upstream.h"
#include "source/common/upstream/load_balancer_context_base.h"
#include "source/common/upstream/od_cds_api_impl.h"

#include "absl/container/node_hash_map.h"

namespace Envoy {
namespace TcpProxy {

constexpr absl::string_view PerConnectionIdleTimeoutMs =
    "envoy.tcp_proxy.per_connection_idle_timeout_ms";
/**
 * ReceiveBeforeConnectKey is the key for the receive_before_connect filter state. The
 * filter state value is a ``StreamInfo::BoolAccessor`` indicating whether the
 * receive_before_connect functionality should be enabled. Network filters setting this filter
 * state should return `StopIteration` in their `onNewConnection` and `onData` methods until they
 * have read the data they need before the upstream connection establishment, and only then allow
 * the filter chain to proceed to the TCP_PROXY filter.
 */
constexpr absl::string_view ReceiveBeforeConnectKey = "envoy.tcp_proxy.receive_before_connect";

/**
 * All tcp proxy stats. @see stats_macros.h
 */
#define ALL_TCP_PROXY_STATS(COUNTER, GAUGE)                                                        \
  COUNTER(downstream_cx_drain_close)                                                               \
  COUNTER(downstream_cx_closed_without_data)                                                       \
  COUNTER(downstream_cx_no_route)                                                                  \
  COUNTER(downstream_cx_overload_close)                                                            \
  COUNTER(downstream_cx_rx_bytes_total)                                                            \
  COUNTER(downstream_cx_total)                                                                     \
  COUNTER(downstream_cx_tx_bytes_total)                                                            \
  COUNTER(downstream_flow_control_paused_reading_total)                                            \
  COUNTER(downstream_flow_control_resumed_reading_total)                                           \
  COUNTER(early_data_received_count_total)                                                         \
  COUNTER(idle_timeout)                                                                            \
  COUNTER(max_downstream_connection_duration)                                                      \
  COUNTER(upstream_flush_total)                                                                    \
  COUNTER(route_delayed_total)                                                                     \
  GAUGE(downstream_cx_rx_bytes_buffered, Accumulate)                                               \
  GAUGE(downstream_cx_tx_bytes_buffered, Accumulate)                                               \
  GAUGE(upstream_flush_active, Accumulate)

/**
 * Tcp proxy stats for on-demand. These stats are generated only if the tcp proxy enables on demand.
 */
#define ON_DEMAND_TCP_PROXY_STATS(COUNTER)                                                         \
  COUNTER(on_demand_cluster_attempt)                                                               \
  COUNTER(on_demand_cluster_missing)                                                               \
  COUNTER(on_demand_cluster_timeout)                                                               \
  COUNTER(on_demand_cluster_success)

/**
 * Struct definition for all tcp proxy stats. @see stats_macros.h
 */
struct TcpProxyStats {
  ALL_TCP_PROXY_STATS(GENERATE_COUNTER_STRUCT, GENERATE_GAUGE_STRUCT)
};

/**
 * Struct definition for on-demand related tcp proxy stats. @see stats_macros.h
 * These stats are available if and only if the tcp proxy enables on-demand.
 * Note that these stats has the same prefix as `TcpProxyStats`.
 */
struct OnDemandStats {
  ON_DEMAND_TCP_PROXY_STATS(GENERATE_COUNTER_STRUCT)
};

class Drainer;
class UpstreamDrainManager;

/**
 * Route is an individual resolved route for a connection.
 */
class Route {
public:
  virtual ~Route() = default;

  /**
   * Check whether this route matches a given connection.
   * @param connection supplies the connection to test against.
   * @return bool true if this route matches a given connection.
   */
  virtual bool matches(Network::Connection& connection) const PURE;

  /**
   * @return const std::string& the upstream cluster that owns the route.
   */
  virtual const std::string& clusterName() const PURE;

  /**
   * @return MetadataMatchCriteria* the metadata that a subset load balancer should match when
   * selecting an upstream host
   */
  virtual const Router::MetadataMatchCriteria* metadataMatchCriteria() const PURE;
};

using RouteConstSharedPtr = std::shared_ptr<const Route>;
using TunnelingConfig =
    envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy_TunnelingConfig;

/**
 * Response headers for the tunneling connections.
 */
class TunnelResponseHeaders : public Http::TunnelResponseHeadersOrTrailersImpl {
public:
  TunnelResponseHeaders(Http::ResponseHeaderMapPtr&& response_headers)
      : response_headers_(std::move(response_headers)) {}
  const Http::HeaderMap& value() const override { return *response_headers_; }
  static const std::string& key();

private:
  const Http::ResponseHeaderMapPtr response_headers_;
};

/**
 * Response trailers for the tunneling connections.
 */
class TunnelResponseTrailers : public Http::TunnelResponseHeadersOrTrailersImpl {
public:
  TunnelResponseTrailers(Http::ResponseTrailerMapPtr&& response_trailers)
      : response_trailers_(std::move(response_trailers)) {}
  const Http::HeaderMap& value() const override { return *response_trailers_; }
  static const std::string& key();

private:
  const Http::ResponseTrailerMapPtr response_trailers_;
};

class Config;
class TunnelingConfigHelperImpl : public TunnelingConfigHelper,
                                  protected Logger::Loggable<Logger::Id::filter> {
public:
  TunnelingConfigHelperImpl(
      Stats::Scope& scope,
      const envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy& config_message,
      Server::Configuration::FactoryContext& context);
  std::string host(const StreamInfo::StreamInfo& stream_info) const override;
  bool usePost() const override { return !post_path_.empty(); }
  const std::string& postPath() const override { return post_path_; }
  Envoy::Http::HeaderEvaluator& headerEvaluator() const override { return *header_parser_; }
  const Envoy::Http::RequestIDExtensionSharedPtr& requestIDExtension() const override {
    return request_id_extension_;
  }

  const Envoy::Router::FilterConfig& routerFilterConfig() const override { return router_config_; }
  void propagateResponseHeaders(Http::ResponseHeaderMapPtr&& headers,
                                const StreamInfo::FilterStateSharedPtr& filter_state,
                                bool tunnel_established) const override;
  void
  propagateResponseTrailers(Http::ResponseTrailerMapPtr&& trailers,
                            const StreamInfo::FilterStateSharedPtr& filter_state) const override;
  Server::Configuration::ServerFactoryContext& serverFactoryContext() const override {
    return server_factory_context_;
  }
  const std::string& requestIDHeader() const override { return request_id_header_; }
  const std::string& requestIDMetadataKey() const override { return request_id_metadata_key_; }

private:
  std::unique_ptr<Envoy::Router::HeaderParser> header_parser_;
  Formatter::FormatterPtr hostname_fmt_;
  const bool propagate_response_headers_;
  const bool propagate_response_trailers_;
  std::string post_path_;
  // Request ID extension for tunneling requests. If null, no request ID is generated.
  Envoy::Http::RequestIDExtensionSharedPtr request_id_extension_;
  // Optional overrides for request ID header name and metadata key.
  std::string request_id_header_;
  std::string request_id_metadata_key_;
  Stats::StatNameManagedStorage route_stat_name_storage_;
  const Router::FilterConfig router_config_;
  Server::Configuration::ServerFactoryContext& server_factory_context_;
};

/**
 * On demand configurations.
 */
class OnDemandConfig {
public:
  OnDemandConfig(const envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy_OnDemand&
                     on_demand_message,
                 Server::Configuration::FactoryContext& context, Stats::Scope& scope);
  Upstream::OdCdsApiHandle& onDemandCds() const { return *odcds_; }
  std::chrono::milliseconds timeout() const { return lookup_timeout_; }
  const OnDemandStats& stats() const { return stats_; }

private:
  static OnDemandStats generateStats(Stats::Scope& scope);
  Upstream::OdCdsApiHandlePtr odcds_;
  // The timeout of looking up the on-demand cluster.
  std::chrono::milliseconds lookup_timeout_;
  // On demand stats.
  OnDemandStats stats_;
};
using OnDemandConfigOptConstRef = OptRef<const OnDemandConfig>;

/**
 * Filter configuration.
 *
 * This configuration holds a TLS slot, and therefore it must be destructed
 * on the main thread.
 */
class Config {
public:
  /**
   * Configuration that can be shared and have an arbitrary lifetime safely.
   */
  class SharedConfig {
  public:
    SharedConfig(const envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy& config,
                 Server::Configuration::FactoryContext& context);
    const TcpProxyStats& stats() { return stats_; }
    const std::optional<std::chrono::milliseconds>& idleTimeout() { return idle_timeout_; }
    bool flushAccessLogOnConnected() const { return flush_access_log_on_connected_; }
    bool flushAccessLogOnStart() const { return flush_access_log_on_start_; }
    const std::optional<std::chrono::milliseconds>& maxDownstreamConnectionDuration() const {
      return max_downstream_connection_duration_;
    }
    const std::optional<double>& maxDownstreamConnectionDurationJitterPercentage() const {
      return max_downstream_connection_duration_jitter_percentage_;
    }
    const std::optional<std::chrono::milliseconds>& accessLogFlushInterval() const {
      return access_log_flush_interval_;
    }
    TunnelingConfigHelperOptConstRef tunnelingConfigHelper() {
      return makeOptRefFromPtr<const TunnelingConfigHelper>(tunneling_config_helper_.get());
    }
    OnDemandConfigOptConstRef onDemandConfig() {
      return makeOptRefFromPtr<const OnDemandConfig>(on_demand_config_.get());
    }
    const BackOffStrategyPtr& backoffStrategy() const { return backoff_strategy_; };
    const Network::ProxyProtocolTLVVector& proxyProtocolTLVs() const {
      return proxy_protocol_tlvs_;
    }
    envoy::extensions::filters::network::tcp_proxy::v3::ProxyProtocolTlvMergePolicy
    proxyProtocolTlvMergePolicy() const {
      return proxy_protocol_tlv_merge_policy_;
    }
    Server::LoadShedPoint* tcpProxyOnDataLoadShedPoint() const {
      return tcp_proxy_on_data_loadshed_point_;
    }
    Server::LoadShedPoint* tcpProxyUpstreamConnectLoadShedPoint() const {
      return tcp_proxy_upstream_connect_loadshed_point_;
    }

    // Evaluate dynamic TLV formatters and combine with static TLVs.
    Network::ProxyProtocolTLVVector
    evaluateDynamicTLVs(const StreamInfo::StreamInfo& stream_info) const;

  private:
    // Structure to hold TLV formatter information.
    struct TlvFormatter {
      uint8_t type;
      Formatter::FormatterPtr formatter;
    };

    static TcpProxyStats generateStats(Stats::Scope& scope);

    static Network::ProxyProtocolTLVVector
    parseTLVs(absl::Span<const envoy::config::core::v3::TlvEntry* const> tlvs,
              Server::Configuration::GenericFactoryContext& context,
              std::vector<TlvFormatter>& dynamic_tlvs);

    // Hold a Scope for the lifetime of the configuration because connections in
    // the UpstreamDrainManager can live longer than the listener.
    const Stats::ScopeSharedPtr stats_scope_;

    const TcpProxyStats stats_;
    bool flush_access_log_on_connected_ : 1;
    const bool flush_access_log_on_start_ : 1;
    std::optional<std::chrono::milliseconds> idle_timeout_;
    std::optional<std::chrono::milliseconds> max_downstream_connection_duration_;
    std::optional<double> max_downstream_connection_duration_jitter_percentage_;
    std::optional<std::chrono::milliseconds> access_log_flush_interval_;
    std::unique_ptr<TunnelingConfigHelper> tunneling_config_helper_;
    std::unique_ptr<OnDemandConfig> on_demand_config_;
    BackOffStrategyPtr backoff_strategy_;
    Network::ProxyProtocolTLVVector proxy_protocol_tlvs_;
    std::vector<TlvFormatter> dynamic_tlv_formatters_;
    envoy::extensions::filters::network::tcp_proxy::v3::ProxyProtocolTlvMergePolicy
        proxy_protocol_tlv_merge_policy_{
            envoy::extensions::filters::network::tcp_proxy::v3::ADD_IF_ABSENT};
    Server::LoadShedPoint* tcp_proxy_on_data_loadshed_point_{nullptr};
    Server::LoadShedPoint* tcp_proxy_upstream_connect_loadshed_point_{nullptr};
  };

  using SharedConfigSharedPtr = std::shared_ptr<SharedConfig>;

  Config(const envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy& config,
         Server::Configuration::FactoryContext& context);

  /**
   * Find out which cluster an upstream connection should be opened to based on the
   * parameters of a downstream connection.
   * @param connection supplies the parameters of the downstream connection for
   * which the proxy needs to open the corresponding upstream.
   * @return the route to be used for the upstream connection.
   * If no route applies, returns nullptr.
   */
  RouteConstSharedPtr getRouteFromEntries(Network::Connection& connection);
  RouteConstSharedPtr getRegularRouteFromEntries(Network::Connection& connection);

  const TcpProxyStats& stats() { return shared_config_->stats(); }
  const AccessLog::InstanceSharedPtrVector& accessLogs() { return access_logs_; }
  uint32_t maxConnectAttempts() const { return max_connect_attempts_; }
  const std::optional<std::chrono::milliseconds>& idleTimeout() {
    return shared_config_->idleTimeout();
  }
  const std::optional<std::chrono::milliseconds>& maxDownstreamConnectionDuration() const {
    return shared_config_->maxDownstreamConnectionDuration();
  }
  const std::optional<double>& maxDownstreamConnectionDurationJitterPercentage() const {
    return shared_config_->maxDownstreamConnectionDurationJitterPercentage();
  }
  const std::optional<std::chrono::milliseconds>
  calculateMaxDownstreamConnectionDurationWithJitter();
  const std::optional<std::chrono::milliseconds>& accessLogFlushInterval() const {
    return shared_config_->accessLogFlushInterval();
  }
  // Return nullptr if there is no tunneling config.
  TunnelingConfigHelperOptConstRef tunnelingConfigHelper() {
    return shared_config_->tunnelingConfigHelper();
  }
  UpstreamDrainManager& drainManager();
  SharedConfigSharedPtr sharedConfig() { return shared_config_; }
  const Router::MetadataMatchCriteria* metadataMatchCriteria() const {
    return cluster_metadata_match_criteria_.get();
  }
  const Network::HashPolicy* hashPolicy() { return hash_policy_.get(); }
  OptRef<Upstream::OdCdsApiHandle> onDemandCds() const {
    auto on_demand_config = shared_config_->onDemandConfig();
    return on_demand_config.has_value() ? makeOptRef(on_demand_config->onDemandCds())
                                        : OptRef<Upstream::OdCdsApiHandle>();
  }
  // This function must not be called if on demand is disabled.
  std::chrono::milliseconds odcdsTimeout() const {
    return shared_config_->onDemandConfig()->timeout();
  }
  // This function must not be called if on demand is disabled.
  const OnDemandStats& onDemandStats() const { return shared_config_->onDemandConfig()->stats(); }
  Random::RandomGenerator& randomGenerator() { return random_generator_; }
  bool flushAccessLogOnConnected() const { return shared_config_->flushAccessLogOnConnected(); }
  bool flushAccessLogOnStart() const { return shared_config_->flushAccessLogOnStart(); }
  Regex::Engine& regexEngine() const { return regex_engine_; }
  const BackOffStrategyPtr& backoffStrategy() const { return shared_config_->backoffStrategy(); };
  const Network::ProxyProtocolTLVVector& proxyProtocolTLVs() const {
    return shared_config_->proxyProtocolTLVs();
  }

  envoy::extensions::filters::network::tcp_proxy::v3::UpstreamConnectMode
  upstreamConnectMode() const {
    return upstream_connect_mode_;
  }

  const std::optional<uint32_t>& maxEarlyDataBytes() const { return max_early_data_bytes_; }
  bool checkDrainClose() const { return check_drain_close_; }
  const Network::DrainDecision& drainDecision() const { return drain_decision_; }
  Network::DrainDirection drainCloseScope() const { return drain_close_scope_; }
  Server::Configuration::ServerFactoryContext& serverFactoryContext() const {
    return server_factory_context_;
  }
  Server::LoadShedPoint* tcpProxyOnDataLoadShedPoint() const {
    return shared_config_->tcpProxyOnDataLoadShedPoint();
  }
  Server::LoadShedPoint* tcpProxyUpstreamConnectLoadShedPoint() const {
    return shared_config_->tcpProxyUpstreamConnectLoadShedPoint();
  }

private:
  struct SimpleRouteImpl : public Route {
    SimpleRouteImpl(const Config& parent, absl::string_view cluster_name);

    // Route
    bool matches(Network::Connection&) const override { return true; }
    const std::string& clusterName() const override { return cluster_name_; }
    const Router::MetadataMatchCriteria* metadataMatchCriteria() const override {
      return parent_.metadataMatchCriteria();
    }

    const Config& parent_;
    std::string cluster_name_;
  };

  class WeightedClusterEntry : public Route {
  public:
    WeightedClusterEntry(const Config& parent,
                         const envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy::
                             WeightedCluster::ClusterWeight& config);

    uint64_t clusterWeight() const { return cluster_weight_; }

    // Route
    bool matches(Network::Connection&) const override { return false; }
    const std::string& clusterName() const override { return cluster_name_; }
    const Router::MetadataMatchCriteria* metadataMatchCriteria() const override {
      if (metadata_match_criteria_) {
        return metadata_match_criteria_.get();
      }
      return parent_.metadataMatchCriteria();
    }

  private:
    const Config& parent_;
    const std::string cluster_name_;
    const uint64_t cluster_weight_;
    Router::MetadataMatchCriteriaConstPtr metadata_match_criteria_;
  };
  using WeightedClusterEntryConstSharedPtr = std::shared_ptr<const WeightedClusterEntry>;

  RouteConstSharedPtr default_route_;
  std::vector<WeightedClusterEntryConstSharedPtr> weighted_clusters_;
  uint64_t total_cluster_weight_;
  AccessLog::InstanceSharedPtrVector access_logs_;
  const uint32_t max_connect_attempts_;
  ThreadLocal::SlotSharedPtr upstream_drain_manager_slot_;
  SharedConfigSharedPtr shared_config_;
  std::unique_ptr<const Router::MetadataMatchCriteria> cluster_metadata_match_criteria_;
  Random::RandomGenerator& random_generator_;
  Server::Configuration::ServerFactoryContext& server_factory_context_;
  std::unique_ptr<const Network::HashPolicyImpl> hash_policy_;
  Regex::Engine& regex_engine_; // Static lifetime object, safe to store as a reference
  envoy::extensions::filters::network::tcp_proxy::v3::UpstreamConnectMode upstream_connect_mode_{
      envoy::extensions::filters::network::tcp_proxy::v3::IMMEDIATE};
  std::optional<uint32_t> max_early_data_bytes_;
  const Network::DrainDecision& drain_decision_;
  const Network::DrainDirection drain_close_scope_{};
  const bool check_drain_close_{false};
};

using ConfigSharedPtr = std::shared_ptr<Config>;

/**
 * Per-connection TCP Proxy Cluster configuration.
 */
class PerConnectionCluster : public StreamInfo::FilterState::Object {
public:
  PerConnectionCluster(absl::string_view cluster) : cluster_(cluster) {}
  const std::string& value() const { return cluster_; }
  std::optional<std::string> serializeAsString() const override { return cluster_; }
  static const std::string& key();

private:
  const std::string cluster_;
};

/**
 * An implementation of a TCP (L3/L4) proxy. This filter will instantiate a new outgoing TCP
 * connection using the defined load balancing proxy for the configured cluster. All data will
 * be proxied back and forth between the two connections.
 */
class Filter : public Network::ReadFilter,
               public Upstream::LoadBalancerContextBase,
               protected Logger::Loggable<Logger::Id::filter>,
               public GenericConnectionPoolCallbacks {
public:
  Filter(ConfigSharedPtr config, Upstream::ClusterManager& cluster_manager);
  ~Filter() override;

  // Network::ReadFilter
  Network::FilterStatus onData(Buffer::Instance& data, bool end_stream) override;
  Network::FilterStatus onNewConnection() override;
  void initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) override;
  bool startUpstreamSecureTransport() override;

  // GenericConnectionPoolCallbacks
  void onGenericPoolReady(StreamInfo::StreamInfo* info, std::unique_ptr<GenericUpstream>&& upstream,
                          Upstream::HostDescriptionConstSharedPtr& host,
                          const Network::ConnectionInfoProvider& address_provider,
                          Ssl::ConnectionInfoConstSharedPtr ssl_info) override;
  void onGenericPoolFailure(ConnectionPool::PoolFailureReason reason,
                            absl::string_view failure_reason,
                            Upstream::HostDescriptionConstSharedPtr host) override;

  // Upstream::LoadBalancerContext
  const Router::MetadataMatchCriteria* metadataMatchCriteria() override;
  std::optional<uint64_t> computeHashKey() override {
    auto hash_policy = config_->hashPolicy();
    if (hash_policy) {
      return hash_policy->generateHash(*downstreamConnection());
    }

    return {};
  }
  const Network::Connection* downstreamConnection() const override {
    return &read_callbacks_->connection();
  }

  StreamInfo::StreamInfo* requestStreamInfo() const override {
    return &read_callbacks_->connection().streamInfo();
  }

  Network::TransportSocketOptionsConstSharedPtr upstreamTransportSocketOptions() const override {
    return transport_socket_options_;
  }

  Network::Socket::OptionsSharedPtr upstreamSocketOptions() const override {
    return upstream_options_;
  }

  // These two functions allow enabling/disabling reads on the upstream and downstream connections.
  // They are called by the Downstream/Upstream Watermark callbacks to limit buffering.
  void readDisableUpstream(bool disable);
  void readDisableDownstream(bool disable);

  struct UpstreamCallbacks : public Tcp::ConnectionPool::UpstreamCallbacks {
    UpstreamCallbacks(Filter* parent) : parent_(parent) {}

    // Tcp::ConnectionPool::UpstreamCallbacks
    void onUpstreamData(Buffer::Instance& data, bool end_stream) override;
    void onEvent(Network::ConnectionEvent event) override;
    void onAboveWriteBufferHighWatermark() override;
    void onBelowWriteBufferLowWatermark() override;

    void onBytesSent();
    void onIdleTimeout();
    void drain(Drainer& drainer);

    // Either parent_ or drainer_ will be non-NULL, but never both. This could be
    // logically be represented as a union, but saving one pointer of memory is
    // outweighed by more type safety/better error handling.
    //
    // Parent starts out as non-NULL. If the downstream connection is closed while
    // the upstream connection still has buffered data to flush, drainer_ becomes
    // non-NULL and parent_ is set to NULL.
    Filter* parent_{};
    Drainer* drainer_{};

    bool on_high_watermark_called_{false};
  };

  StreamInfo::StreamInfo& getStreamInfo();
  class HttpStreamDecoderFilterCallbacks : public Http::StreamDecoderFilterCallbacks,
                                           public ScopeTrackedObject {
  public:
    HttpStreamDecoderFilterCallbacks(Filter* parent);
    // Http::StreamDecoderFilterCallbacks
    OptRef<const Network::Connection> connection() override {
      return parent_->read_callbacks_->connection();
    }
    StreamInfo::StreamInfo& streamInfo() override { return parent_->getStreamInfo(); }
    const ScopeTrackedObject& scope() override { return *this; }
    Event::Dispatcher& dispatcher() override {
      return parent_->read_callbacks_->connection().dispatcher();
    }
    void resetStream(Http::StreamResetReason, absl::string_view) override {
      IS_ENVOY_BUG("Not implemented. Unexpected call to resetStream()");
    };
    OptRef<const Router::Route> route() override { return makeOptRefFromPtr(route_.get()); }
    Router::RouteConstSharedPtr routeSharedPtr() override { return route_; }
    OptRef<const Upstream::ClusterInfo> clusterInfo() override {
      const auto info =
          parent_->cluster_manager_.getThreadLocalCluster(parent_->route_->clusterName())->info();
      return makeOptRefFromPtr<const Upstream::ClusterInfo>(info.get());
    }
    Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() override {
      return parent_->cluster_manager_.getThreadLocalCluster(parent_->route_->clusterName())
          ->info();
    }
    uint64_t streamId() const override {
      auto sip = parent_->getStreamInfo().getStreamIdProvider();
      if (sip) {
        return sip->toInteger().value();
      }
      return 0;
    }
    Tracing::Span& activeSpan() override { return parent_->active_span_; }
    OptRef<const Tracing::Config> tracingConfig() const override {
      return makeOptRef<const Tracing::Config>(parent_->tracing_config_);
    }
    void continueDecoding() override {}
    void addDecodedData(Buffer::Instance&, bool) override {}
    void injectDecodedDataToFilterChain(Buffer::Instance&, bool) override {}
    void injectDecodedHeadersToFilterChain(bool) override {}
    Http::RequestTrailerMap& addDecodedTrailers() override { return *request_trailer_map_; }
    Http::MetadataMapVector& addDecodedMetadata() override {
      static Http::MetadataMapVector metadata_map_vector;
      return metadata_map_vector;
    }
    const Buffer::Instance* decodingBuffer() override { return nullptr; }
    void modifyDecodingBuffer(std::function<void(Buffer::Instance&)>) override {}
    void sendLocalReply(Http::Code, absl::string_view,
                        std::function<void(Http::ResponseHeaderMap& headers)>,
                        const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) override {
    }
    void sendGoAwayAndClose(bool graceful [[maybe_unused]] = false) override {}
    void encode1xxHeaders(Http::ResponseHeaderMapPtr&&) override {}
    Http::ResponseHeaderMapOptRef informationalHeaders() override { return {}; }
    void encodeHeaders(Http::ResponseHeaderMapPtr&&, bool, absl::string_view) override {}
    Http::ResponseHeaderMapOptRef responseHeaders() override { return {}; }
    void encodeData(Buffer::Instance&, bool) override {}
    Http::RequestHeaderMapOptRef requestHeaders() override { return {}; }
    Http::RequestTrailerMapOptRef requestTrailers() override { return {}; }
    void encodeTrailers(Http::ResponseTrailerMapPtr&&) override {}
    Http::ResponseTrailerMapOptRef responseTrailers() override { return {}; }
    void encodeMetadata(Http::MetadataMapPtr&&) override {}
    void onDecoderFilterAboveWriteBufferHighWatermark() override {
      parent_->upstream_callbacks_->onAboveWriteBufferHighWatermark();
    }
    void onDecoderFilterBelowWriteBufferLowWatermark() override {
      parent_->upstream_callbacks_->onBelowWriteBufferLowWatermark();
    }
    void addDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks&) override {}
    void removeDownstreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks&) override {}
    void addSidestreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks&) override {}
    void removeSidestreamWatermarkCallbacks(Http::DownstreamWatermarkCallbacks&) override {}
    bool downstreamAboveHighWatermark() const override { return false; }
    void addUpstreamWatermarkCallbacks(Http::UpstreamWatermarkCallbacks&) override {}
    void removeUpstreamWatermarkCallbacks(Http::UpstreamWatermarkCallbacks&) override {}
    void setBufferLimit(uint64_t) override {}
    uint64_t bufferLimit() override { return 0; }
    bool recreateStream(const Http::ResponseHeaderMap*) override { return false; }
    void addUpstreamSocketOptions(const Network::Socket::OptionsSharedPtr&) override {}
    Network::Socket::OptionsSharedPtr getUpstreamSocketOptions() const override { return nullptr; }
    const Router::RouteSpecificFilterConfig* mostSpecificPerFilterConfig() const override {
      return nullptr;
    }
    Router::RouteSpecificFilterConfigs perFilterConfigs() const override { return {}; }
    Buffer::BufferMemoryAccountSharedPtr account() const override { return nullptr; }
    void setUpstreamOverrideHost(Upstream::LoadBalancerContext::OverrideHost) override {}
    OptRef<const Upstream::LoadBalancerContext::OverrideHost>
    upstreamOverrideHost() const override {
      return {};
    }
    bool shouldLoadShed() const override { return false; }
    void restoreContextOnContinue(ScopeTrackedObjectStack& tracked_object_stack) override {
      tracked_object_stack.add(*this);
    }
    Http::Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() override { return {}; }
    OptRef<Http::DownstreamStreamFilterCallbacks> downstreamCallbacks() override { return {}; }
    OptRef<Http::UpstreamStreamFilterCallbacks> upstreamCallbacks() override { return {}; }
    void resetIdleTimer() override {}
    // std::optional<absl::string_view> upstreamOverrideHost() const override {
    //   return std::nullopt;
    // }
    absl::string_view filterConfigName() const override { return ""; }

    // ScopeTrackedObject
    void dumpState(std::ostream& os, int indent_level) const override {
      const char* spaces = spacesForLevel(indent_level);
      os << spaces << "TcpProxy " << this << DUMP_MEMBER(streamId()) << "\n";
      DUMP_DETAILS(parent_->getStreamInfo().upstreamInfo());
    }
    Filter* parent_{};
    Http::RequestTrailerMapPtr request_trailer_map_;
    std::shared_ptr<Http::NullRouteImpl> route_;
  };
  Tracing::NullSpan active_span_;
  const Tracing::Config& tracing_config_;

protected:
  struct DownstreamCallbacks : public Network::ConnectionCallbacks {
    DownstreamCallbacks(Filter& parent) : parent_(parent) {}

    // Network::ConnectionCallbacks
    void onEvent(Network::ConnectionEvent event) override { parent_.onDownstreamEvent(event); }
    void onAboveWriteBufferHighWatermark() override;
    void onBelowWriteBufferLowWatermark() override;
    void onDrain(Network::ConnectionDrainEvent drain_event) override {
      if (!parent_.connection_drain_event_.has_value()) {
        parent_.connection_drain_event_ = drain_event;
      }
    }

    Filter& parent_;
    bool on_high_watermark_called_{false};
  };

  enum class UpstreamFailureReason {
    ConnectFailed,
    NoHealthyUpstream,
    ResourceLimitExceeded,
    NoRoute,
  };

  // Callbacks for different error and success states during connection establishment
  virtual RouteConstSharedPtr pickRoute() {
    return config_->getRouteFromEntries(read_callbacks_->connection());
  }

  virtual void onInitFailure(UpstreamFailureReason reason);
  void initialize(Network::ReadFilterCallbacks& callbacks, bool set_connection_stats);

  // Create connection to the upstream cluster. This function can be repeatedly called on upstream
  // connection failure.
  Network::FilterStatus establishUpstreamConnection();

  // The callback upon on demand cluster discovery response.
  void onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus cluster_status);

  bool maybeTunnel(Upstream::ThreadLocalCluster& cluster);
  void onConnectMaxAttempts();
  void onConnectTimeout();
  void onDownstreamEvent(Network::ConnectionEvent event);
  void onUpstreamData(Buffer::Instance& data, bool end_stream);
  void onUpstreamEvent(Network::ConnectionEvent event);
  void maybeCloseDownstreamForDrainClose();
  // Returns true if the downstream connection should now be drain-closed.
  bool shouldDrainClose();
  void onUpstreamConnection();
  void onIdleTimeout();
  void resetIdleTimer();
  void disableIdleTimer();
  void onMaxDownstreamConnectionDuration();
  void onAccessLogFlushInterval();
  void resetAccessLogFlushTimer();
  void flushAccessLog(AccessLog::AccessLogType access_log_type);
  void disableAccessLogFlushTimer();
  void onRetryTimer();
  void enableRetryTimer();
  void disableRetryTimer();

public:
  // Public for testing purposes
  void onDownstreamTlsHandshakeComplete();

protected:
  const ConfigSharedPtr config_;
  Upstream::ClusterManager& cluster_manager_;
  Network::ReadFilterCallbacks* read_callbacks_{};

  DownstreamCallbacks downstream_callbacks_;
  // Set when the downstream connection is notified of a drain sequence via onDrain(). Carries the
  // drain start time and strategy so the drain-close decision can be computed at the connection
  // level (see shouldDrainClose()).
  std::optional<Network::ConnectionDrainEvent> connection_drain_event_;
  // The drain type of the listener owning the downstream connection, used to decide whether
  // /healthcheck/fail should drain-close it. Read from the connection in initialize().
  // See Network::shouldDrainClose().
  envoy::config::listener::v3::Listener::DrainType drain_type_{
      envoy::config::listener::v3::Listener::DEFAULT};
  // Latched when the filter is created so it is not re-read on every read or write. See
  // shouldDrainClose().
  const bool use_connection_event_drain_ = false;
  Event::TimerPtr idle_timer_;
  Event::TimerPtr connection_duration_timer_;
  Event::TimerPtr access_log_flush_timer_;
  Event::TimerPtr retry_timer_;

  // A pointer to the on demand cluster lookup when lookup is in flight.
  Upstream::ClusterDiscoveryCallbackHandlePtr cluster_discovery_handle_;

  std::shared_ptr<UpstreamCallbacks> upstream_callbacks_; // shared_ptr required for passing as a
                                                          // read filter.
  // The upstream handle (either TCP or HTTP). This is set in onGenericPoolReady and should persist
  // until either the upstream or downstream connection is terminated.
  std::unique_ptr<GenericUpstream> upstream_;
  // The connection pool used to set up |upstream_|.
  // This will be non-null from when an upstream connection is attempted until
  // it either succeeds or fails.
  std::unique_ptr<GenericConnPool> generic_conn_pool_;
  // Time the filter first attempted to connect to the upstream after the
  // cluster is discovered. Capture the first time as the filter may try multiple times to connect
  // to the upstream.
  std::optional<MonotonicTime> initial_upstream_connection_start_time_;
  RouteConstSharedPtr route_;
  Router::MetadataMatchCriteriaConstPtr metadata_match_criteria_;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;
  Network::Socket::OptionsSharedPtr upstream_options_;
  std::optional<std::chrono::milliseconds> idle_timeout_;
  uint32_t connect_attempts_{};
  bool connecting_{};
  bool downstream_closed_{};
  // Stores the ReceiveBeforeConnect filter state value which can be set by preceding
  // filters in the filter chain. When the filter state is set, TCP_PROXY doesn't disable
  // downstream read during initialization. This feature can hence be used by preceding filters
  // in the filter chain to read data from the downstream connection (for eg: to parse SNI) before
  // the upstream connection is established.
  bool receive_before_connect_{false};
  bool early_data_end_stream_{false};
  Buffer::OwnedImpl early_data_buffer_;
  HttpStreamDecoderFilterCallbacks upstream_decoder_filter_callbacks_;

  // Connection establishment mode configuration.
  envoy::extensions::filters::network::tcp_proxy::v3::UpstreamConnectMode connect_mode_{
      envoy::extensions::filters::network::tcp_proxy::v3::IMMEDIATE};
  bool waiting_for_tls_handshake_{false};
  bool tls_handshake_complete_{false};
  bool initial_data_received_{false};
  bool read_disabled_due_to_buffer_{false}; // Track if we disabled reading due to buffer overflow.
  uint32_t max_buffered_bytes_{65536};      // Default 64KB.
  bool delay_route_selection_{false};
};

// Common base for upstreams that need to finish flushing after the downstream connection has
// been closed. The TcpProxy Filter is destroyed when the downstream connection is closed, so
// handling the upstream here allows it to finish draining or timeout. TcpDrainer (raw TCP, or an
// HTTP/1 CONNECT connection) and HttpDrainer (an HTTP/2 or HTTP/3 CONNECT stream) are the two
// concrete subclasses, both owned by UpstreamDrainManager.
class Drainer : public Event::DeferredDeletable, protected Logger::Loggable<Logger::Id::filter> {
public:
  ~Drainer() override = default;

  virtual void onEvent(Network::ConnectionEvent event) PURE;
  virtual void onData(Buffer::Instance& data, bool end_stream) PURE;
  virtual void onIdleTimeout() PURE;
  virtual void onBytesSent() PURE;
  virtual void cancelDrain() PURE;
  virtual Event::Dispatcher& dispatcher() PURE;
};

using DrainerPtr = std::unique_ptr<Drainer>;

// Drains a raw TCP (or HTTP/1 CONNECT) upstream connection. Cancels the drain as soon as any
// upstream data arrives, mirroring what the kernel would do on a connection whose application
// has closed the read side.
class TcpDrainer : public Drainer {
public:
  TcpDrainer(UpstreamDrainManager& parent, const Config::SharedConfigSharedPtr& config,
             const std::shared_ptr<Filter::UpstreamCallbacks>& callbacks,
             Tcp::ConnectionPool::ConnectionDataPtr&& conn_data, Event::TimerPtr&& idle_timer,
             std::optional<std::chrono::milliseconds> idle_timeout,
             const Upstream::HostDescriptionConstSharedPtr& upstream_host);

  // Drainer
  void onEvent(Network::ConnectionEvent event) override;
  void onData(Buffer::Instance& data, bool end_stream) override;
  void onIdleTimeout() override;
  void onBytesSent() override;
  void cancelDrain() override;
  Event::Dispatcher& dispatcher() override;

private:
  UpstreamDrainManager& parent_;
  std::shared_ptr<Filter::UpstreamCallbacks> callbacks_;
  Tcp::ConnectionPool::ConnectionDataPtr upstream_conn_data_;
  Event::TimerPtr idle_timer_;
  std::optional<std::chrono::milliseconds> idle_timeout_;
  Upstream::HostDescriptionConstSharedPtr upstream_host_;
  Config::SharedConfigSharedPtr config_;
};

// Drains an HTTP/2 or HTTP/3 CONNECT stream left open by GenericUpstream::isDraining() ==
// true (see HttpUpstream::canDrain()/CombinedUpstream). Unlike TcpDrainer, upstream data arriving
// during the drain is discarded rather than cancelling the drain: the bug this exists for is
// exactly the case where the upstream is still responding while the request body is still
// flow-control blocked, so cancelling on data would make the drain useless for that case.
class HttpDrainer : public Drainer {
public:
  HttpDrainer(UpstreamDrainManager& parent, const Config::SharedConfigSharedPtr& config,
              const std::shared_ptr<Filter::UpstreamCallbacks>& callbacks,
              std::unique_ptr<GenericUpstream>&& upstream, Event::TimerPtr&& idle_timer,
              std::optional<std::chrono::milliseconds> idle_timeout,
              const Upstream::HostDescriptionConstSharedPtr& upstream_host,
              Event::Dispatcher& dispatcher);

  // Drainer
  void onEvent(Network::ConnectionEvent event) override;
  void onData(Buffer::Instance& data, bool end_stream) override;
  void onIdleTimeout() override;
  void onBytesSent() override {}
  void cancelDrain() override;
  Event::Dispatcher& dispatcher() override { return dispatcher_; }

private:
  UpstreamDrainManager& parent_;
  std::shared_ptr<Filter::UpstreamCallbacks> callbacks_;
  std::unique_ptr<GenericUpstream> upstream_;
  Event::TimerPtr idle_timer_;
  std::optional<std::chrono::milliseconds> idle_timeout_;
  Upstream::HostDescriptionConstSharedPtr upstream_host_;
  Config::SharedConfigSharedPtr config_;
  Event::Dispatcher& dispatcher_;
};

class UpstreamDrainManager : public ThreadLocal::ThreadLocalObject {
public:
  ~UpstreamDrainManager() override;
  void add(const Config::SharedConfigSharedPtr& config,
           Tcp::ConnectionPool::ConnectionDataPtr&& upstream_conn_data,
           const std::shared_ptr<Filter::UpstreamCallbacks>& callbacks,
           Event::TimerPtr&& idle_timer, std::optional<std::chrono::milliseconds> idle_timeout,
           const Upstream::HostDescriptionConstSharedPtr& upstream_host);
  void add(const Config::SharedConfigSharedPtr& config, std::unique_ptr<GenericUpstream>&& upstream,
           const std::shared_ptr<Filter::UpstreamCallbacks>& callbacks,
           Event::TimerPtr&& idle_timer, std::optional<std::chrono::milliseconds> idle_timeout,
           const Upstream::HostDescriptionConstSharedPtr& upstream_host,
           Event::Dispatcher& dispatcher);
  void remove(Drainer& drainer, Event::Dispatcher& dispatcher);

private:
  // This must be a map instead of set because there is no way to move elements
  // out of a set, and these elements get passed to deferredDelete() instead of
  // being deleted in-place. The key and value will always be equal.
  absl::node_hash_map<Drainer*, DrainerPtr> drainers_;
};

} // namespace TcpProxy
} // namespace Envoy
