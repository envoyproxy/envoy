#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/random_generator.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/filter_factory.h"
#include "envoy/http/hash_policy.h"
#include "envoy/local_info/local_info.h"
#include "envoy/router/router_filter_interface.h"
#include "envoy/router/shadow_writer.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/filter_config.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/hash.h"
#include "source/common/common/hex.h"
#include "source/common/common/logger.h"
#include "source/common/config/well_known_names.h"
#include "source/common/http/filter_chain_helper.h"
#include "source/common/http/headers.h"
#include "source/common/http/sidestream_watermark.h"
#include "source/common/http/utility.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/metadatamatchcriteria_impl.h"
#include "source/common/router/upstream_request.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/upstream/load_balancer_context_base.h"
#include "source/common/upstream/upstream_factory_context_impl.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/match.h"

namespace Envoy {
namespace Router {

/**
 * Struct definition for all router filter stats. @see stats_macros.h
 */
MAKE_STATS_STRUCT(FilterStats, StatNames, ALL_ROUTER_STATS);

/**
 * Router filter utilities split out for ease of testing.
 */
class FilterUtility {
public:
  struct HedgingParams {
    bool hedge_on_per_try_timeout_ : 1;
  };

  class StrictHeaderChecker {
  public:
    struct HeaderCheckResult {
      bool valid_ = true;
      const Http::HeaderEntry* entry_;
    };

    using ParseRetryFlagsFunc = std::function<std::pair<uint32_t, bool>(absl::string_view)>;

    static HeaderCheckResult hasValidRetryFields(const Http::HeaderEntry* header_entry,
                                                 const ParseRetryFlagsFunc& parse_fn) {
      HeaderCheckResult r;
      if (header_entry) {
        const auto flags_and_validity = parse_fn(header_entry->value().getStringView());
        r.valid_ = flags_and_validity.second;
        r.entry_ = header_entry;
      }
      return r;
    }

    static HeaderCheckResult isInteger(const Http::HeaderEntry* header_entry) {
      HeaderCheckResult r;
      if (header_entry) {
        uint64_t out;
        r.valid_ = absl::SimpleAtoi(header_entry->value().getStringView(), &out);
        r.entry_ = header_entry;
      }
      return r;
    }
  };

  /**
   * Returns response_time / timeout, as a  percentage as [0, 100]. Returns 0
   * if there is no timeout.
   * @param response_time supplies the response time thus far.
   * @param timeout supplies  the timeout to get the percentage of.
   * @return the percentage of timeout [0, 100] for stats use.
   */
  static uint64_t percentageOfTimeout(const std::chrono::milliseconds response_time,
                                      const std::chrono::milliseconds timeout);

  /**
   * Set the :scheme header using the best information available. In order this is
   * - whether the upstream connection is using TLS if use_upstream is true
   * - existing scheme header if valid
   * - x-forwarded-proto header if valid
   * - whether the downstream connection is using TLS
   */
  static void setUpstreamScheme(Http::RequestHeaderMap& headers, bool downstream_ssl,
                                bool upstream_ssl, bool use_upstream);

  /**
   * Determine whether a request should be shadowed.
   * @param policy supplies the route's shadow policy.
   * @param runtime supplies the runtime to lookup the shadow key in.
   * @param stable_random supplies the random number to use when determining whether shadowing
   *        should take place.
   * @return TRUE if shadowing should take place.
   */
  static bool shouldShadow(const ShadowPolicy& policy, Runtime::Loader& runtime,
                           uint64_t stable_random);

  /**
   * Determine the final timeout to use based on the route as well as the request headers.
   * @param route supplies the request route.
   * @param request_headers supplies the request headers.
   * @param insert_envoy_expected_request_timeout_ms insert
   *        x-envoy-expected-request-timeout-ms?
   * @param grpc_request tells if the request is a gRPC request.
   * @return TimeoutData for both the global and per try timeouts.
   */
  static TimeoutData finalTimeout(const RouteEntry& route, Http::RequestHeaderMap& request_headers,
                                  bool insert_envoy_expected_request_timeout_ms, bool grpc_request,
                                  bool per_try_timeout_hedging_enabled,
                                  bool respect_expected_rq_timeout);

  /**
   * Set the x-envoy-expected-request-timeout-ms and grpc-timeout headers if needed.
   * @param elapsed_time time elapsed since completion of the downstream request
   * @param timeout final TimeoutData to use for the request
   * @param request_headers the request headers to modify
   * @param insert_envoy_expected_request_timeout_ms insert
   *        x-envoy-expected-request-timeout-ms?
   * @param grpc_request tells if the request is a gRPC request.
   * @param per_try_timeout_headging_enabled is request hedging enabled?
   */
  static void setTimeoutHeaders(uint64_t elapsed_time, const TimeoutData& timeout,
                                const RouteEntry& route, Http::RequestHeaderMap& request_headers,
                                bool insert_envoy_expected_request_timeout_ms, bool grpc_request,
                                bool per_try_timeout_hedging_enabled);

  /**
   * Try to parse a header entry that may have a timeout field
   *
   * @param header_timeout_entry header entry which may contain a timeout value.
   * @return result timeout value from header. It will return nullopt if parse failed.
   */
  static std::optional<std::chrono::milliseconds>
  tryParseHeaderTimeout(const Http::HeaderEntry& header_timeout_entry);

  /**
   * Try to set global timeout.
   *
   * @param header_timeout_entry header entry which may contain a timeout value.
   * @param timeout timeout data to set from header timeout entry.
   */
  static void trySetGlobalTimeout(const Http::HeaderEntry& header_timeout_entry,
                                  TimeoutData& timeout);

  /**
   * Determine the final hedging settings after applying randomized behavior.
   * @param route supplies the request route.
   * @param request_headers supplies the request headers.
   * @return HedgingParams the final parameters to use for request hedging.
   */
  static HedgingParams finalHedgingParams(const RouteEntry& route,
                                          Http::RequestHeaderMap& request_headers);
};

/**
 * Configuration for the router filter.
 */
class FilterConfig : public Http::FilterChainFactory {
public:
  FilterConfig(Server::Configuration::CommonFactoryContext& factory_context, Stats::Scope& scope,
               Stats::StatName stat_prefix, Stats::Scope& stats_prefix_scope,
               Upstream::ClusterManager& cm, Runtime::Loader& runtime,
               Random::RandomGenerator& random, ShadowWriterPtr&& shadow_writer,
               bool emit_dynamic_stats, bool start_child_span, bool suppress_envoy_headers,
               bool respect_expected_rq_timeout, bool suppress_grpc_request_failure_code_stats,
               bool flush_upstream_log_on_upstream_stream, bool reject_connect_request_early_data,
               const Protobuf::RepeatedPtrField<std::string>& strict_check_headers,
               TimeSource& time_source, Http::Context& http_context,
               Router::Context& router_context)
      : factory_context_(factory_context), router_context_(router_context), scope_(scope), cm_(cm),
        runtime_(runtime),
        default_stats_(router_context_.statNames(), stats_prefix_scope, stat_prefix),
        random_(random), emit_dynamic_stats_(emit_dynamic_stats),
        start_child_span_(start_child_span), suppress_envoy_headers_(suppress_envoy_headers),
        respect_expected_rq_timeout_(respect_expected_rq_timeout),
        suppress_grpc_request_failure_code_stats_(suppress_grpc_request_failure_code_stats),
        flush_upstream_log_on_upstream_stream_(flush_upstream_log_on_upstream_stream),
        reject_connect_request_early_data_(reject_connect_request_early_data),
        http_context_(http_context), zone_name_(factory_context.localInfo().zoneStatName()),
        shadow_writer_(std::move(shadow_writer)), time_source_(time_source) {
    for (const auto& header : strict_check_headers) {
      if (absl::EqualsIgnoreCase(header,
                                 Http::Headers::get().EnvoyUpstreamRequestTimeoutMs.get())) {
        envoy_upstream_rq_timeout_ms_ = true;
      } else if (absl::EqualsIgnoreCase(
                     header, Http::Headers::get().EnvoyUpstreamRequestPerTryTimeoutMs.get())) {
        envoy_upstream_rq_per_try_timeout_ms_ = true;
      } else if (absl::EqualsIgnoreCase(header, Http::Headers::get().EnvoyMaxRetries.get())) {
        envoy_max_retries_ = true;
      } else if (absl::EqualsIgnoreCase(header, Http::Headers::get().EnvoyRetryOn.get())) {
        envoy_retry_on_ = true;
      } else if (absl::EqualsIgnoreCase(header, Http::Headers::get().EnvoyRetryGrpcOn.get())) {
        envoy_retry_grpc_on_ = true;
      }
    }
  }

  static absl::StatusOr<std::unique_ptr<FilterConfig>>
  create(Server::Configuration::ServerFactoryContext& context,
         Server::Configuration::ExtraFactoryContext& extra_context, ShadowWriterPtr&& shadow_writer,
         const envoy::extensions::filters::http::router::v3::Router& config);

protected:
  FilterConfig(Server::Configuration::ServerFactoryContext& context,
               Server::Configuration::ExtraFactoryContext& extra_context,
               Stats::StatName stat_prefix, Stats::Scope& stats_prefix_scope,
               ShadowWriterPtr&& shadow_writer,
               const envoy::extensions::filters::http::router::v3::Router& config,
               absl::Status& creation_status);

public:
  bool createFilterChain(Http::FilterChainFactoryCallbacks& callbacks) const override {
    // Currently there is no default filter chain, so only_create_if_configured true doesn't make
    // sense.
    if (upstream_http_filter_factories_.empty()) {
      return false;
    }
    Http::FilterChainUtility::createFilterChainForFactories(callbacks,
                                                            upstream_http_filter_factories_);
    return true;
  }

  bool createUpgradeFilterChain(absl::string_view, const UpgradeMap*,
                                Http::FilterChainFactoryCallbacks&) const override {
    // Upgrade filter chains not yet supported for upstream HTTP filters.
    return false;
  }

  using HeaderVector = std::vector<Http::LowerCaseString>;
  using HeaderVectorPtr = std::unique_ptr<HeaderVector>;

  ShadowWriter& shadowWriter() { return *shadow_writer_; }
  TimeSource& timeSource() { return time_source_; }

  Server::Configuration::CommonFactoryContext& factory_context_;
  Router::Context& router_context_;
  Stats::Scope& scope_;
  Upstream::ClusterManager& cm_;
  Runtime::Loader& runtime_;
  FilterStats default_stats_;
  Random::RandomGenerator& random_;
  const bool emit_dynamic_stats_ : 1;
  const bool start_child_span_ : 1;
  const bool suppress_envoy_headers_ : 1;
  const bool respect_expected_rq_timeout_ : 1;
  const bool suppress_grpc_request_failure_code_stats_ : 1;
  bool envoy_upstream_rq_timeout_ms_ : 1 = false;
  bool envoy_upstream_rq_per_try_timeout_ms_ : 1 = false;
  bool envoy_max_retries_ : 1 = false;
  bool envoy_retry_on_ : 1 = false;
  bool envoy_retry_grpc_on_ : 1 = false;
  const bool flush_upstream_log_on_upstream_stream_;
  const bool reject_connect_request_early_data_;
  std::optional<std::chrono::milliseconds> upstream_log_flush_interval_;
  std::list<AccessLog::InstanceSharedPtr> upstream_logs_;
  Http::Context& http_context_;
  Stats::StatName zone_name_;
  Stats::StatName empty_stat_name_;
  // The upstream filter config provider manager is an *unpinned* singleton, so it is kept alive
  // only by its holders. Each dynamic (ECDS) provider in upstream_http_filter_factories_ owns a
  // FilterConfigSubscription that holds a raw reference back to this manager and writes through it
  // from its destructor, so the manager must outlive the factories below. Declared first so that it
  // is destroyed last.
  std::shared_ptr<Http::UpstreamFilterConfigProviderManager>
      upstream_filter_config_provider_manager_;
  std::unique_ptr<Server::Configuration::UpstreamFactoryContext> upstream_ctx_;
  Http::FilterChainUtility::FilterFactoriesList upstream_http_filter_factories_;

private:
  ShadowWriterPtr shadow_writer_;
  TimeSource& time_source_;
};

using FilterConfigSharedPtr = std::shared_ptr<FilterConfig>;

class UpstreamRequest;
using UpstreamRequestPtr = std::unique_ptr<UpstreamRequest>;

/**
 * Service routing filter.
 */
class Filter : Logger::Loggable<Logger::Id::router>,
               public Http::StreamDecoderFilter,
               public Upstream::LoadBalancerContextBase,
               public RouterFilterInterface {
public:
  Filter(const FilterConfigSharedPtr& config, FilterStats& stats);

  ~Filter() override;

  static StreamInfo::CoreResponseFlag
  streamResetReasonToResponseFlag(Http::StreamResetReason reset_reason);

  // Http::StreamFilterBase
  void onDestroy() override;

  Http::LocalErrorStatus onLocalReply(const LocalReplyData&) override {
    // If there's a local reply (e.g. timeout) during host selection, cancel host
    // selection.
    if (host_selection_cancelable_) {
      host_selection_cancelable_->cancel();
      host_selection_cancelable_.reset();
    }
    saw_local_reply_ = true;
    // Clean up the upstream_requests_.
    resetAll();
    return Http::LocalErrorStatus::Continue;
  }

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;

  bool continueDecodeHeaders(Http::RequestHeaderMap& headers, bool end_stream,
                             GenericConnPoolPtr generic_conn_pool);

  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;
  Http::FilterMetadataStatus decodeMetadata(Http::MetadataMap& metadata_map) override;
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override;

  // Upstream::LoadBalancerContext
  std::optional<uint64_t> computeHashKey() override {
    if (route_entry_ && downstream_headers_) {
      // Use cluster-level hash policy if available (most specific wins).
      // If no cluster-level policy is configured, fall back to route-level policy.
      const Http::HashPolicy* hash_policy =
          cluster_ != nullptr ? cluster_->httpProtocolOptions().hashPolicy() : nullptr;
      if (hash_policy == nullptr) {
        hash_policy = route_entry_->hashPolicy();
      }

      if (hash_policy) {
        return hash_policy->generateHash(
            *downstream_headers_, callbacks_->streamInfo(),
            [this](absl::string_view key, absl::string_view path, std::chrono::seconds max_age,
                   absl::Span<const Http::CookieAttribute> attributes) -> std::string {
              return addDownstreamSetCookie(key, path, max_age, attributes);
            });
      }
    }
    return {};
  }
  const Router::MetadataMatchCriteria* metadataMatchCriteria() override {
    if (!route_entry_) {
      return nullptr;
    }

    // Have we been called before? If so, there's no need to recompute because
    // by the time this method is called for the first time, route_entry_ should
    // not change anymore.
    if (metadata_match_ != nullptr) {
      return metadata_match_.get();
    }

    OptRef<const Protobuf::Struct> connection_metadata;
    const auto* downstream_conn = downstreamConnection();
    if (downstream_conn != nullptr) {
      const auto& connection_fm = downstream_conn->streamInfo().dynamicMetadata().filter_metadata();
      if (const auto it = connection_fm.find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
          it != connection_fm.end()) {
        connection_metadata = makeOptRef<const Protobuf::Struct>(it->second);
      }
    }

    OptRef<const Protobuf::Struct> request_metadata;
    const auto& request_fm = callbacks_->streamInfo().dynamicMetadata().filter_metadata();
    if (const auto it = request_fm.find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
        it != request_fm.end()) {
      request_metadata = makeOptRef<const Protobuf::Struct>(it->second);
    }

    // The precedence is: request metadata > connection metadata > route criteria.
    // We start with the route's criteria and sequentially merge others on top.
    const auto* base_criteria = route_entry_->metadataMatchCriteria();
    Router::MetadataMatchCriteriaConstPtr merged_criteria;

    const auto* current_base = base_criteria;

    // Merge connection metadata, if it exists.
    if (connection_metadata) {
      merged_criteria =
          current_base ? current_base->mergeMatchCriteria(*connection_metadata)
                       : std::make_unique<Router::MetadataMatchCriteriaImpl>(*connection_metadata);
      current_base = merged_criteria.get();
    }

    // Merge request metadata, if it exists.
    if (request_metadata) {
      merged_criteria =
          current_base ? current_base->mergeMatchCriteria(*request_metadata)
                       : std::make_unique<Router::MetadataMatchCriteriaImpl>(*request_metadata);
    }

    // If merged_criteria is null, no merges occurred. Return the original base criteria.
    if (!merged_criteria) {
      return base_criteria;
    }

    // Otherwise, cache the newly created criteria and return it.
    metadata_match_ = std::move(merged_criteria);
    return metadata_match_.get();
  }
  const Network::Connection* downstreamConnection() const override {
    return callbacks_->connection().ptr();
  }
  StreamInfo::StreamInfo* requestStreamInfo() const override { return &callbacks_->streamInfo(); }
  const Http::RequestHeaderMap* downstreamHeaders() const override { return downstream_headers_; }

  bool shouldSelectAnotherHost(const Upstream::Host& host) override {
    // We only care about host selection when performing a retry, at which point we consult the
    // RetryState to see if we're configured to avoid certain hosts during retries.
    if (!is_retry_) {
      return false;
    }

    ASSERT(retry_state_);
    return retry_state_->shouldSelectAnotherHost(host);
  }

  const Upstream::HealthyAndDegradedLoad& determinePriorityLoad(
      const Upstream::PrioritySet& priority_set,
      const Upstream::HealthyAndDegradedLoad& original_priority_load,
      const Upstream::RetryPriority::PriorityMappingFunc& priority_mapping_func) override {
    // We only modify the priority load on retries.
    if (!is_retry_) {
      return original_priority_load;
    }
    return retry_state_->priorityLoadForRetry(requestStreamInfo(), priority_set,
                                              original_priority_load, priority_mapping_func);
  }

  uint32_t hostSelectionRetryCount() const override {
    if (!is_retry_) {
      return 1;
    }
    return retry_state_->hostSelectionMaxAttempts();
  }

  Network::Socket::OptionsSharedPtr upstreamSocketOptions() const override {
    return (upstream_options_ != nullptr) ? upstream_options_
                                          : callbacks_->getUpstreamSocketOptions();
  }

  Network::TransportSocketOptionsConstSharedPtr upstreamTransportSocketOptions() const override {
    return transport_socket_options_;
  }

  OptRef<const OverrideHost> overrideHostToSelect() const override {
    if (is_retry_) {
      return {};
    }
    return callbacks_->upstreamOverrideHost();
  }
  void setHeadersModifier(std::function<void(Http::ResponseHeaderMap&)> modifier) override {
    modify_headers_from_upstream_lb_ = std::move(modifier);
  }

  void onAsyncHostSelection(Upstream::HostConstSharedPtr&& host, std::string&& details) override;

  /**
   * Set a computed cookie to be sent with the downstream headers.
   * @param key supplies the size of the cookie
   * @param max_age the lifetime of the cookie
   * @param  path the path of the cookie, or ""
   * @return std::string the value of the new cookie
   */
  std::string addDownstreamSetCookie(absl::string_view key, absl::string_view path,
                                     std::chrono::seconds max_age,
                                     absl::Span<const Http::CookieAttribute> attributes) {
    // The cookie value should be the same per connection so that if multiple
    // streams race on the same path, they all receive the same cookie.
    // Since the downstream port is part of the hashed value, multiple HTTP1
    // connections can receive different cookies if they race on requests.
    std::string value;
    const Network::Connection* conn = downstreamConnection();
    // Async-client-driven router invocations (ext_authz, ratelimit side calls,
    // mirror/shadow) have a null downstream connection. Previously this path
    // would unconditionally dereference `conn` to compose the per-connection
    // seed, which crashed the worker. Skip the connection-derived seed and degrade
    // to a stable empty seed for those callers; the resulting cookie value is
    // hashed identically across all such async invocations, which preserves
    // hash-stability requirements for the cookie hash policy.
    if (conn == nullptr) {
      return std::string();
    }
    value = conn->connectionInfoProvider().remoteAddress()->asString() +
            conn->connectionInfoProvider().localAddress()->asString();

    const std::string cookie_value = Hex::uint64ToHex(HashUtil::xxHash64(value));
    downstream_set_cookies_.emplace_back(
        Http::Utility::makeSetCookieValue(key, cookie_value, path, max_age, true, attributes));
    return cookie_value;
  }

  // RouterFilterInterface
  void onUpstream1xxHeaders(Http::ResponseHeaderMapPtr&& headers,
                            UpstreamRequest& upstream_request) override;
  void onUpstreamHeaders(uint64_t response_code, Http::ResponseHeaderMapPtr&& headers,
                         UpstreamRequest& upstream_request, bool end_stream) override;
  void onUpstreamData(Buffer::Instance& data, UpstreamRequest& upstream_request,
                      bool end_stream) override;
  void onUpstreamTrailers(Http::ResponseTrailerMapPtr&& trailers,
                          UpstreamRequest& upstream_request) override;
  void onUpstreamMetadata(Http::MetadataMapPtr&& metadata_map) override;
  void onUpstreamReset(Http::StreamResetReason reset_reason, absl::string_view transport_failure,
                       UpstreamRequest& upstream_request) override;
  void onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr host,
                              bool pool_success) override;
  void onPerTryTimeout(UpstreamRequest& upstream_request) override;
  void onPerTryIdleTimeout(UpstreamRequest& upstream_request) override;
  void onStreamMaxDurationReached(UpstreamRequest& upstream_request) override;
  void setupRouteTimeoutForWebsocketUpgrade() override;
  void disableRouteTimeoutForWebsocketUpgrade() override;
  Http::StreamDecoderFilterCallbacks* callbacks() override { return callbacks_; }
  Upstream::ClusterInfoConstSharedPtr cluster() override { return cluster_; }
  FilterConfig& config() override { return *config_; }
  TimeoutData timeout() override { return timeout_; }
  std::optional<std::chrono::milliseconds> dynamicMaxStreamDuration() const override {
    return dynamic_max_stream_duration_;
  }
  Http::RequestHeaderMap* downstreamHeaders() override { return downstream_headers_; }
  Http::RequestTrailerMap* downstreamTrailers() override { return downstream_trailers_; }
  bool downstreamResponseStarted() const override { return downstream_response_started_; }
  bool downstreamEndStream() const override { return downstream_end_stream_; }
  uint32_t attemptCount() const override { return attempt_count_; }
  const std::list<UpstreamRequestPtr>& upstreamRequests() const { return upstream_requests_; }

  TimeSource& timeSource() { return config_->timeSource(); }
  const Route* route() const { return route_.get(); }
  const FilterStats& stats() { return stats_; }
  bool awaitingHost() { return host_selection_cancelable_ != nullptr; }

protected:
  void setRequestBodyBufferLimit(uint64_t buffer_limit) {
    request_body_buffer_limit_ = buffer_limit;
  }

  uint64_t calculateEffectiveBufferLimit() const;
  // Drops the request body kept for retries and internal redirects once they are given up.
  void dropKeptBody(const Buffer::Instance* decoding_buffer, const Buffer::Instance& data);

private:
  friend class UpstreamRequest;

  enum class TimeoutRetry { Yes, No };

  void onPerTryTimeoutCommon(UpstreamRequest& upstream_request, Stats::Counter& error_counter,
                             const std::string& response_code_details);
  Stats::StatName upstreamZone(Upstream::HostDescriptionOptConstRef upstream_host);
  void chargeUpstreamCode(uint64_t response_status_code,
                          const Http::ResponseHeaderMap& response_headers,
                          Upstream::HostDescriptionOptConstRef upstream_host, bool dropped);
  void chargeUpstreamCode(Http::Code code, Upstream::HostDescriptionOptConstRef upstream_host,
                          bool dropped);
  Http::FilterHeadersStatus checkStrictHeaders(const Http::RequestHeaderMap& headers);
  void chargeUpstreamAbort(Http::Code code, bool dropped, UpstreamRequest& upstream_request);
  void cleanup();
  virtual RetryStatePtr createRetryState(const RetryPolicy& policy,
                                         Http::RequestHeaderMap& request_headers,
                                         const Upstream::ClusterInfo& cluster,
                                         Server::Configuration::CommonFactoryContext& context,
                                         Event::Dispatcher& dispatcher,
                                         Upstream::ResourcePriority priority) PURE;

  GenericConnPoolPtr createConnPool(Upstream::ThreadLocalCluster& thread_local_cluster,
                                    const Upstream::HostConstSharedPtr& host);
  void maybeEnableUpstreamHalfClose(const GenericConnPool& conn_pool);
  UpstreamRequestPtr createUpstreamRequest();
  std::optional<absl::string_view> getShadowCluster(const ShadowPolicy& shadow_policy,
                                                    const Http::HeaderMap& headers) const;
  void applyShadowPolicyHeaders(const ShadowPolicy& shadow_policy,
                                Http::RequestHeaderMap& headers) const;
  // Collects the downstream request's dynamic ``envoy.lb`` metadata (request over connection) for
  // forwarding to shadow streams, mirroring ``metadataMatchCriteria()``. Empty if none is present.
  envoy::config::core::v3::Metadata shadowDynamicMetadata() const;
  bool maybeRetryReset(Http::StreamResetReason reset_reason, UpstreamRequest& upstream_request,
                       TimeoutRetry is_timeout_retry);
  // Returns false when router request body buffering is disabled and downstream has not yet sent
  // end-of-stream, so retries fail closed instead of racing with mid-upload chunks.
  bool canRetryWithBodyBufferingState() const {
    return !callbacks_->streamInfo().shouldDisableRequestBodyBuffering() ||
           downstream_end_stream_received_;
  }
  uint32_t numRequestsAwaitingHeaders();
  // Returns true if the downstream response has started and no upstream request is left. This is
  // the state after an upstream HTTP filter local reply that is not retried completes the response
  // while the request is still being decoded. There is nothing left to proxy the request to.
  bool responseCompletedWithoutUpstreamRequest() const {
    return downstream_response_started_ && upstream_requests_.empty();
  }
  void onGlobalTimeout();
  void onRequestComplete();
  void onResponseTimeout();
  // Handle an upstream request aborted due to a local timeout.
  void onSoftPerTryTimeout();
  void onSoftPerTryTimeout(UpstreamRequest& upstream_request);
  void onUpstreamTimeoutAbort(StreamInfo::CoreResponseFlag response_flag,
                              absl::string_view details);
  // Handle an "aborted" upstream request, meaning we didn't see response
  // headers (e.g. due to a reset). Handles recording stats and responding
  // downstream if appropriate.
  void onUpstreamAbort(Http::Code code, StreamInfo::CoreResponseFlag response_flag,
                       absl::string_view body, bool dropped, absl::string_view details,
                       std::optional<Grpc::Status::GrpcStatus> grpc_status = std::nullopt);
  void onUpstreamComplete(UpstreamRequest& upstream_request);
  // Reset all in-flight upstream requests.
  void resetAll();
  // Reset all in-flight upstream requests that do NOT match the passed argument. This is used
  // if a "good" response comes back and we return downstream, so there is no point in waiting
  // for the remaining upstream requests to return.
  void resetOtherUpstreams(UpstreamRequest& upstream_request);
  void sendNoHealthyUpstreamResponse(absl::string_view details,
                                     std::optional<Http::Code> failure_status = std::nullopt);
  bool setupRedirect(const Http::ResponseHeaderMap& headers);
  bool convertRequestHeadersForInternalRedirect(Http::RequestHeaderMap& downstream_headers,
                                                const Http::ResponseHeaderMap& upstream_headers,
                                                const Http::HeaderEntry& internal_redirect,
                                                uint64_t status_code);
  // Whether the host's first response byte arrived.
  bool hostResponseStarted(UpstreamRequest& upstream_request);
  // Result to report when an upstream request times out. Only a timeout after the last request
  // byte was sent upstream (or, for CONNECT and upgrades without a body, after the headers) and
  // before the first response byte is request level. A timeout under the alt response is always
  // connection level, CONNECT and upgrades without a body included.
  Upstream::Outlier::Result timeoutResult(UpstreamRequest& upstream_request);
  void updateOutlierDetection(Upstream::Outlier::Result result, UpstreamRequest& upstream_request,
                              std::optional<uint64_t> code);
  void completeRetry();
  void clearRouterAutoSniAndSan();
  void updateUpstreamTransportSocketOptions(const Http::RequestHeaderMap& headers);
  void doRetry(bool can_send_early_data, bool can_use_http3, TimeoutRetry is_timeout_retry);
  void continueDoRetry(bool can_send_early_data, bool can_use_http3, TimeoutRetry is_timeout_retry,
                       GenericConnPoolPtr generic_conn_pool);
  void updateStatsOnNoRetry(RetryStatus retry_status);
  void updateStatsOnDoRetry(RetryState::DoRetryType do_retry_type);

  void runRetryOptionsPredicates(UpstreamRequest& retriable_request);
  // Returns the effective retry policy to use for this request.
  // Cluster-level retry policy takes precedence over route-level retry policy.
  const Router::RetryPolicy* getEffectiveRetryPolicy() const;
  // Called immediately after a non-5xx header is received from upstream, performs stats accounting
  // and handle difference between gRPC and non-gRPC requests.
  void handleNon5xxResponseHeaders(std::optional<Grpc::Status::GrpcStatus> grpc_status,
                                   UpstreamRequest& upstream_request, bool end_stream,
                                   uint64_t grpc_to_http_status);
  Http::Context& httpContext() { return config_->http_context_; }
  bool checkDropOverload(Upstream::ThreadLocalCluster& cluster);
  // Process Orca Load Report if necessary (e.g. cluster has lrsReportMetricNames).
  void maybeProcessOrcaLoadReport(const Envoy::Http::HeaderMap& headers_or_trailers,
                                  UpstreamRequest& upstream_request);
  bool isEarlyConnectData();
  void removeShadowStream(Http::AsyncClient::OngoingRequest* shadow_stream);
  GenericConnPoolPtr createConnPoolOrHandleFailure(Upstream::HostConstSharedPtr host,
                                                   Upstream::ThreadLocalCluster* cluster,
                                                   absl::string_view selection_details,
                                                   std::optional<Http::Code> failure_status);

  const FilterConfigSharedPtr config_;
  Http::StreamDecoderFilterCallbacks* callbacks_{};
  RouteConstSharedPtr route_;
  const RouteEntry* route_entry_{};
  // Expired clusters that we tried. Keep track of them to ensure they stay alive until the request
  // is complete.
  absl::InlinedVector<Upstream::ClusterInfoConstSharedPtr, 4> expired_clusters_;
  Upstream::ClusterInfoConstSharedPtr cluster_;
  RetryStatePtr retry_state_;
  std::unique_ptr<Stats::StatNameDynamicStorage> alt_stat_prefix_;
  const VirtualCluster* request_vcluster_{};
  RouteStatsContextOptRef route_stats_context_;
  std::function<void(GenericConnPoolPtr)> on_host_selected_;
  std::unique_ptr<Upstream::AsyncHostSelectionHandle> host_selection_cancelable_;
  Event::TimerPtr response_timeout_;
  TimeoutData timeout_;
  std::list<UpstreamRequestPtr> upstream_requests_;
  FilterStats stats_;
  // Tracks which upstream request "wins" and will have the corresponding
  // response forwarded downstream
  UpstreamRequest* final_upstream_request_ = nullptr;
  Http::RequestHeaderMap* downstream_headers_{};
  Http::RequestTrailerMap* downstream_trailers_{};
  MonotonicTime downstream_request_complete_time_;
  MetadataMatchCriteriaConstPtr metadata_match_;
  std::function<void(Http::ResponseHeaderMap&)> modify_headers_;
  std::function<void(Http::ResponseHeaderMap&)> modify_headers_from_upstream_lb_;
  // The stream lifetime configured by request header.
  std::optional<std::chrono::milliseconds> dynamic_max_stream_duration_;
  // list of cookies to add to upstream headers
  std::vector<std::string> downstream_set_cookies_;

  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;
  Network::Socket::OptionsSharedPtr upstream_options_;
  // Ongoing shadow streams which have not yet received end stream.
  // Inlined vector is used here under the assumption that most cases will have only single or
  // double stream, and this avoids heap allocation in that case.
  absl::InlinedVector<Http::AsyncClient::OngoingRequest*, 2> shadow_streams_;

  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  uint64_t request_body_buffer_limit_{std::numeric_limits<uint64_t>::max()};
  // Bytes this filter added to the decoding buffer to keep the request body. See dropKeptBody().
  uint64_t kept_body_length_{};
  uint32_t attempt_count_{0};
  uint32_t pending_retries_{0};
  Http::Code timeout_response_code_ = Http::Code::GatewayTimeout;
  FilterUtility::HedgingParams hedging_params_;
  Http::StreamFilterSidestreamWatermarkCallbacks watermark_callbacks_;
  bool grpc_request_ : 1 = false;
  bool exclude_http_code_stats_ : 1 = false;
  bool downstream_response_started_ : 1 = false;
  bool downstream_end_stream_ : 1 = false;
  // Set as soon as end_stream is observed from downstream (before forwarding to upstream), so
  // synchronous resets or upstream filter local replies on the final frame can still retry.
  bool downstream_end_stream_received_ : 1 = false;
  bool is_retry_ : 1 = false;
  bool include_attempt_count_in_request_ : 1 = false;
  bool include_timeout_retry_header_in_request_ : 1 = false;
  bool request_buffer_overflowed_ : 1 = false;
  bool upstream_half_close_enabled_ : 1 = false;
  bool upstream_request_started_ : 1 = false;
  // True if cross-cluster retry is enabled: refreshClusterOnRetry is set in the effective retry
  // policy and there is no hedge policy (hedging is incompatible with cross-cluster retry).
  bool cross_cluster_retry_ : 1 = false;
  // True if decodeData() skipped router body buffering for non-empty request data because the
  // stream opted out via StreamInfo::shouldDisableRequestBodyBuffering().
  bool skipped_request_body_buffering_ : 1 = false;
  // Indicate that ORCA report is received to process it only once in either response headers or
  // trailers.
  bool orca_load_report_received_ : 1 = false;
  // Cached runtime flag value for reject_early_connect_data to avoid evaluating it on every data
  // chunk.
  bool reject_early_connect_data_enabled_ : 1 = false;
  // Latched from the per-filter buffer flag when the router is created, which may differ from the
  // value the filter manager latched for the stream. With per-filter buffers, the body kept for
  // retries stays in the router's own buffer and counts towards the stream buffer limit until it is
  // dropped. See dropKeptBody().
  bool drop_kept_body_ : 1 = false;
  bool saw_local_reply_ : 1 = false;
  bool auto_sni_applied_ : 1 = false;
  bool auto_san_applied_ : 1 = false;
  const bool refresh_transport_and_lb_on_retry_ : 1;
  bool retry_complete_ : 1 = false;
  bool destroyed_ : 1 = false;
};

class ProdFilter : public Filter {
public:
  using Filter::Filter;

private:
  // Filter
  RetryStatePtr createRetryState(const RetryPolicy& policy, Http::RequestHeaderMap& request_headers,
                                 const Upstream::ClusterInfo& cluster,
                                 Server::Configuration::CommonFactoryContext& context,
                                 Event::Dispatcher& dispatcher,
                                 Upstream::ResourcePriority priority) override;
};

} // namespace Router
} // namespace Envoy
