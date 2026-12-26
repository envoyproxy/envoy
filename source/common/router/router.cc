#include "source/common/router/router.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/grpc/status.h"
#include "envoy/http/conn_pool.h"
#include "envoy/runtime/runtime.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/health_check_host_monitor.h"
#include "envoy/upstream/upstream.h"

#include "source/common/access_log/access_log_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/logger.h"
#include "source/common/common/utility.h"
#include "source/common/config/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/network/upstream_socket_options_filter_state.h"
#include "source/common/network/upstream_subject_alt_names.h"
#include "source/common/orca/orca_load_metrics.h"
#include "source/common/orca/orca_parser.h"
#include "source/common/router/debug_config.h"
#include "source/common/router/retry_state_impl.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/common/upstream/host_utility.h"
#include "source/server/generic_factory_context.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/numbers.h"

namespace Envoy {
namespace Router {
namespace {
constexpr absl::string_view NumInternalRedirectsFilterStateName = "num_internal_redirects";

uint32_t getLength(const Buffer::Instance* instance) { return instance ? instance->length() : 0; }

bool schemeIsHttp(const Http::RequestHeaderMap& downstream_headers,
                  OptRef<const Network::Connection> connection) {
  if (Http::Utility::schemeIsHttp(downstream_headers.getSchemeValue())) {
    return true;
  }
  if (connection.has_value() && !connection->ssl()) {
    return true;
  }
  return false;
}

constexpr uint64_t TimeoutPrecisionFactor = 100;

// Internal to the router. Marks an upstream connection whose termination outlier detection has
// already counted.
constexpr absl::string_view ConnectionTerminationCountedFilterStateName =
    "envoy.router.outlier_detection_connection_termination_counted";

class ConnectionTerminationCounted : public StreamInfo::FilterState::Object {};

// Returns true if outlier detection has already counted the termination of the upstream connection
// the request ran on, and marks that connection as counted otherwise. Every in-tree upstream that
// raises ConnectionTermination hands onPoolReady the stream info of its upstream connection, so
// every stream on that connection shares its filter state, and of the streams that one close resets
// only the first counts. This relies on ConnectionTermination being raised only when the connection
// closes, since a marked connection counts no later termination, so an upstream filter that resets
// one stream of an open connection with ConnectionTermination leaves that connection's later close
// uncounted. No in-tree upstream filter resets with that reason. On HTTP/3 the per-stream mapping
// of QUIC_STREAM_CONNECTION_ERROR keeps to that, since quiche decodes no IETF RESET_STREAM or
// STOP_SENDING code to it and Envoy does not negotiate RESET_STREAM_AT.
bool checkAndMarkConnectionTerminationCounted(UpstreamRequest& upstream_request) {
  const StreamInfo::FilterStateSharedPtr& filter_state =
      upstream_request.streamInfo().upstreamInfo()->upstreamFilterState();
  // Defensive. Every in-tree upstream raises ConnectionTermination after onPoolReady, which sets
  // the upstream filter state. Only an upstream filter that resets its stream with
  // ConnectionTermination before then finds a null one, which counts as before.
  if (filter_state == nullptr) {
    return false;
  }
  if (filter_state->getDataReadOnly<ConnectionTerminationCounted>(
          ConnectionTerminationCountedFilterStateName) != nullptr) {
    return true;
  }
  // This replaces an object of another type under this name, which only config or a loaded
  // extension can set.
  filter_state->setData(ConnectionTerminationCountedFilterStateName,
                        std::make_shared<ConnectionTerminationCounted>(),
                        StreamInfo::FilterState::LifeSpan::Connection);
  return false;
}

} // namespace

absl::StatusOr<std::unique_ptr<FilterConfig>>
FilterConfig::create(Server::Configuration::ServerFactoryContext& context,
                     Server::Configuration::ExtraFactoryContext& extra_context,
                     ShadowWriterPtr&& shadow_writer,
                     const envoy::extensions::filters::http::router::v3::Router& config) {
  Stats::Scope& stats_prefix_scope = extra_context.statsPrefixScopeOr(context);
  Stats::StatNameManagedStorage stat_prefix(extra_context.statsPrefixOr(),
                                            stats_prefix_scope.symbolTable());
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<FilterConfig>(
      new FilterConfig(context, extra_context, stat_prefix.statName(), stats_prefix_scope,
                       std::move(shadow_writer), config, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

FilterConfig::FilterConfig(Server::Configuration::ServerFactoryContext& context,
                           Server::Configuration::ExtraFactoryContext& extra_context,
                           Stats::StatName stat_prefix, Stats::Scope& stats_prefix_scope,
                           ShadowWriterPtr&& shadow_writer,
                           const envoy::extensions::filters::http::router::v3::Router& config,
                           absl::Status& creation_status)
    : FilterConfig(
          context, extra_context.scopeOr(context), stat_prefix, stats_prefix_scope,
          context.clusterManager(), context.runtime(), context.api().randomGenerator(),
          std::move(shadow_writer), PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, dynamic_stats, true),
          config.start_child_span(), config.suppress_envoy_headers(),
          config.respect_expected_rq_timeout(), config.suppress_grpc_request_failure_code_stats(),
          config.has_upstream_log_options()
              ? config.upstream_log_options().flush_upstream_log_on_upstream_stream()
              : false,
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, reject_connect_request_early_data, false),
          config.strict_check_headers(), context.api().timeSource(), context.httpContext(),
          context.routerContext()) {
  Server::GenericFactoryContextImpl generic_context(context, scope_, extra_context.visitor,
                                                    extra_context.init_manager);
  for (const auto& upstream_log : config.upstream_log()) {
    upstream_logs_.push_back(AccessLog::AccessLogFactory::fromProto(upstream_log, generic_context));
  }

  if (config.has_upstream_log_options() &&
      config.upstream_log_options().has_upstream_log_flush_interval()) {
    upstream_log_flush_interval_ = std::chrono::milliseconds(DurationUtil::durationToMilliseconds(
        config.upstream_log_options().upstream_log_flush_interval()));
  }

  if (!config.upstream_http_filters().empty()) {
    // TODO(wbpcode): To validate the terminal filter is upstream codec filter by the proto.
    // Retained as a member: the manager is an unpinned singleton, and the ECDS subscriptions
    // created below hold a raw reference to it that they dereference on destruction.
    upstream_filter_config_provider_manager_ =
        Http::FilterChainUtility::createSingletonUpstreamFilterConfigProviderManager(context);
    const std::string prefix =
        Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.upstream_http_filters_correct_stats_prefix")
            ? extra_context.stats_prefix
            : EMPTY_STRING;
    upstream_ctx_ = std::make_unique<Upstream::UpstreamFactoryContextImpl>(
        context, generic_context.initManager(), scope_, extra_context.stats_prefix_scope,
        extra_context.stats_prefix);
    Http::FilterChainHelper<Server::Configuration::UpstreamFactoryContext,
                            Server::Configuration::UpstreamHttpFilterConfigFactory>
        helper(*upstream_filter_config_provider_manager_, context, context.clusterManager(),
               *upstream_ctx_, prefix);
    SET_AND_RETURN_IF_NOT_OK(helper.processFilters(config.upstream_http_filters(),
                                                   "router upstream http", "router upstream http",
                                                   upstream_http_filter_factories_),
                             creation_status);
  }
}

// Express percentage as [0, TimeoutPrecisionFactor] because stats do not accept floating point
// values, and getting multiple significant figures on the histogram would be nice.
uint64_t FilterUtility::percentageOfTimeout(const std::chrono::milliseconds response_time,
                                            const std::chrono::milliseconds timeout) {
  // Timeouts of 0 are considered infinite. Any portion of an infinite timeout used is still
  // none of it.
  if (timeout.count() == 0) {
    return 0;
  }

  return static_cast<uint64_t>(response_time.count() * TimeoutPrecisionFactor / timeout.count());
}

void FilterUtility::setUpstreamScheme(Http::RequestHeaderMap& headers, bool downstream_ssl,
                                      bool upstream_ssl, bool use_upstream) {
  if (use_upstream) {
    if (upstream_ssl) {
      headers.setReferenceScheme(Http::Headers::get().SchemeValues.Https);
    } else {
      headers.setReferenceScheme(Http::Headers::get().SchemeValues.Http);
    }
    return;
  }

  if (Http::Utility::schemeIsValid(headers.getSchemeValue())) {
    return;
  }
  // After all the changes in https://github.com/envoyproxy/envoy/issues/14587
  // this path should only occur if a buggy filter has removed the :scheme
  // header. In that case best-effort set from X-Forwarded-Proto.
  absl::string_view xfp = headers.getForwardedProtoValue();
  if (Http::Utility::schemeIsValid(xfp)) {
    headers.setScheme(xfp);
    return;
  }

  if (downstream_ssl) {
    headers.setReferenceScheme(Http::Headers::get().SchemeValues.Https);
  } else {
    headers.setReferenceScheme(Http::Headers::get().SchemeValues.Http);
  }
}

bool FilterUtility::shouldShadow(const ShadowPolicy& policy, Runtime::Loader& runtime,
                                 uint64_t stable_random) {

  // The policy's default value is set correctly regardless of whether there is a runtime key
  // or not, thus this call is sufficient for all cases (100% if no runtime set, otherwise
  // using the default value within the runtime fractional percent setting).
  return runtime.snapshot().featureEnabled(policy.runtimeKey(), policy.defaultValue(),
                                           stable_random);
}

TimeoutData FilterUtility::finalTimeout(const RouteEntry& route,
                                        Http::RequestHeaderMap& request_headers,
                                        bool insert_envoy_expected_request_timeout_ms,
                                        bool grpc_request, bool per_try_timeout_hedging_enabled,
                                        bool respect_expected_rq_timeout) {
  // See if there is a user supplied timeout in a request header. If there is we take that.
  // Otherwise if the request is gRPC and a maximum gRPC timeout is configured we use the timeout
  // in the gRPC headers (or infinity when gRPC headers have no timeout), but cap that timeout to
  // the configured maximum gRPC timeout (which may also be infinity, represented by a 0 value),
  // or the default from the route config otherwise.
  TimeoutData timeout;
  if (!route.usingNewTimeouts()) {
    if (grpc_request && route.maxGrpcTimeout()) {
      const std::chrono::milliseconds max_grpc_timeout = route.maxGrpcTimeout().value();
      auto header_timeout = Grpc::Common::getGrpcTimeout(request_headers);
      std::chrono::milliseconds grpc_timeout =
          header_timeout ? header_timeout.value() : std::chrono::milliseconds(0);
      if (route.grpcTimeoutOffset()) {
        // We only apply the offset if it won't result in grpc_timeout hitting 0 or below, as
        // setting it to 0 means infinity and a negative timeout makes no sense.
        const auto offset = *route.grpcTimeoutOffset();
        if (offset < grpc_timeout) {
          grpc_timeout -= offset;
        }
      }

      // Cap gRPC timeout to the configured maximum considering that 0 means infinity.
      if (max_grpc_timeout != std::chrono::milliseconds(0) &&
          (grpc_timeout == std::chrono::milliseconds(0) || grpc_timeout > max_grpc_timeout)) {
        grpc_timeout = max_grpc_timeout;
      }
      timeout.global_timeout_ = grpc_timeout;
    } else {
      timeout.global_timeout_ = route.timeout();
    }
  }
  timeout.per_try_timeout_ = route.retryPolicy()->perTryTimeout();
  timeout.per_try_idle_timeout_ = route.retryPolicy()->perTryIdleTimeout();

  uint64_t header_timeout;

  if (respect_expected_rq_timeout) {
    // Check if there is timeout set by egress Envoy.
    // If present, use that value as route timeout and don't override
    // *x-envoy-expected-rq-timeout-ms* header. At this point *x-envoy-upstream-rq-timeout-ms*
    // header should have been sanitized by egress Envoy.
    const Http::HeaderEntry* header_expected_timeout_entry =
        request_headers.EnvoyExpectedRequestTimeoutMs();
    if (header_expected_timeout_entry) {
      trySetGlobalTimeout(*header_expected_timeout_entry, timeout);
    } else {
      const Http::HeaderEntry* header_timeout_entry =
          request_headers.EnvoyUpstreamRequestTimeoutMs();

      if (header_timeout_entry) {
        trySetGlobalTimeout(*header_timeout_entry, timeout);
        request_headers.removeEnvoyUpstreamRequestTimeoutMs();
      }
    }
  } else {
    const Http::HeaderEntry* header_timeout_entry = request_headers.EnvoyUpstreamRequestTimeoutMs();

    if (header_timeout_entry) {
      trySetGlobalTimeout(*header_timeout_entry, timeout);
      request_headers.removeEnvoyUpstreamRequestTimeoutMs();
    }
  }

  // See if there is a per try/retry timeout. If it's >= global we just ignore it.
  const absl::string_view per_try_timeout_entry =
      request_headers.getEnvoyUpstreamRequestPerTryTimeoutMsValue();
  if (!per_try_timeout_entry.empty()) {
    if (absl::SimpleAtoi(per_try_timeout_entry, &header_timeout) &&
        header_timeout <= static_cast<uint64_t>(std::chrono::milliseconds::max().count())) {
      timeout.per_try_timeout_ = std::chrono::milliseconds(header_timeout);
    }
    request_headers.removeEnvoyUpstreamRequestPerTryTimeoutMs();
  }

  if (timeout.per_try_timeout_ >= timeout.global_timeout_ && timeout.global_timeout_.count() != 0) {
    timeout.per_try_timeout_ = std::chrono::milliseconds(0);
  }

  setTimeoutHeaders(0, timeout, route, request_headers, insert_envoy_expected_request_timeout_ms,
                    grpc_request, per_try_timeout_hedging_enabled);

  return timeout;
}

void FilterUtility::setTimeoutHeaders(uint64_t elapsed_time, const TimeoutData& timeout,
                                      const RouteEntry& route,
                                      Http::RequestHeaderMap& request_headers,
                                      bool insert_envoy_expected_request_timeout_ms,
                                      bool grpc_request, bool per_try_timeout_hedging_enabled) {

  const uint64_t global_timeout = timeout.global_timeout_.count();

  // See if there is any timeout to write in the expected timeout header.
  uint64_t expected_timeout = timeout.per_try_timeout_.count();

  // Use the global timeout if no per try timeout was specified or if we're
  // doing hedging when there are per try timeouts. Either of these scenarios
  // mean that the upstream server can use the full global timeout.
  if (per_try_timeout_hedging_enabled || expected_timeout == 0) {
    expected_timeout = global_timeout;
  }

  // If the expected timeout is 0 set no timeout, as Envoy treats 0 as infinite timeout.
  if (expected_timeout > 0) {

    if (global_timeout > 0) {
      if (elapsed_time >= global_timeout) {
        // We are out of time, but 0 would be an infinite timeout. So instead we send a 1ms timeout
        // and assume the timers armed by onRequestComplete() will fire very soon.
        expected_timeout = 1;
      } else {
        expected_timeout = std::min(expected_timeout, global_timeout - elapsed_time);
      }
    }

    if (insert_envoy_expected_request_timeout_ms) {
      request_headers.setEnvoyExpectedRequestTimeoutMs(expected_timeout);
    }

    // If we've configured max_grpc_timeout, override the grpc-timeout header with
    // the expected timeout. This ensures that the optional per try timeout is reflected
    // in grpc-timeout, ensuring that the upstream gRPC server is aware of the actual timeout.
    if (grpc_request && !route.usingNewTimeouts() && route.maxGrpcTimeout()) {
      Grpc::Common::toGrpcTimeout(std::chrono::milliseconds(expected_timeout), request_headers);
    }
  }
}

std::optional<std::chrono::milliseconds>
FilterUtility::tryParseHeaderTimeout(const Http::HeaderEntry& header_timeout_entry) {
  uint64_t header_timeout;
  if (absl::SimpleAtoi(header_timeout_entry.value().getStringView(), &header_timeout) &&
      header_timeout <= static_cast<uint64_t>(std::chrono::milliseconds::max().count())) {
    return std::chrono::milliseconds(header_timeout);
  }
  return std::nullopt;
}

void FilterUtility::trySetGlobalTimeout(const Http::HeaderEntry& header_timeout_entry,
                                        TimeoutData& timeout) {
  const auto timeout_ms = tryParseHeaderTimeout(header_timeout_entry);
  if (timeout_ms.has_value()) {
    timeout.global_timeout_ = timeout_ms.value();
  }
}

FilterUtility::HedgingParams
FilterUtility::finalHedgingParams(const RouteEntry& route,
                                  Http::RequestHeaderMap& request_headers) {
  HedgingParams hedging_params;
  hedging_params.hedge_on_per_try_timeout_ = route.hedgePolicy().hedgeOnPerTryTimeout();

  const Http::HeaderEntry* hedge_on_per_try_timeout_entry =
      request_headers.EnvoyHedgeOnPerTryTimeout();
  if (hedge_on_per_try_timeout_entry) {
    if (hedge_on_per_try_timeout_entry->value() == "true") {
      hedging_params.hedge_on_per_try_timeout_ = true;
    }
    if (hedge_on_per_try_timeout_entry->value() == "false") {
      hedging_params.hedge_on_per_try_timeout_ = false;
    }

    request_headers.removeEnvoyHedgeOnPerTryTimeout();
  }

  return hedging_params;
}

Filter::Filter(const FilterConfigSharedPtr& config, FilterStats& stats)
    : config_(config), stats_(stats),
      reject_early_connect_data_enabled_(config->reject_connect_request_early_data_),
      drop_kept_body_(ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.filter_manager_per_filter_buffer")),
      refresh_transport_and_lb_on_retry_(ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.router_refresh_transport_and_lb_on_retry")) {}

Filter::~Filter() {
  // Upstream resources should already have been cleaned.
  ASSERT(upstream_requests_.empty());
  ASSERT(!retry_state_ || retry_complete_);
  retry_state_.reset();
}

Stats::StatName Filter::upstreamZone(Upstream::HostDescriptionOptConstRef upstream_host) {
  return upstream_host ? upstream_host->localityZoneStatName() : config_->empty_stat_name_;
}

void Filter::chargeUpstreamCode(uint64_t response_status_code,
                                const Http::ResponseHeaderMap& response_headers,
                                Upstream::HostDescriptionOptConstRef upstream_host, bool dropped) {
  // Passing the response_status_code explicitly is an optimization to avoid
  // multiple calls to slow Http::Utility::getResponseStatus.
  ASSERT(response_status_code == Http::Utility::getResponseStatus(response_headers));
  if (config_->emit_dynamic_stats_ && !callbacks_->streamInfo().healthCheck()) {
    const Http::HeaderEntry* upstream_canary_header = response_headers.EnvoyUpstreamCanary();
    const bool is_canary = (upstream_canary_header && upstream_canary_header->value() == "true") ||
                           (upstream_host ? upstream_host->canary() : false);
    const bool internal_request = Http::HeaderUtility::isEnvoyInternalRequest(*downstream_headers_);

    Stats::StatName upstream_zone = upstreamZone(upstream_host);
    Http::CodeStats::ResponseStatInfo info{
        config_->scope_,
        cluster_->statsScope(),
        config_->empty_stat_name_,
        response_status_code,
        internal_request,
        route_->virtualHost().statName(),
        request_vcluster_ ? request_vcluster_->statName() : config_->empty_stat_name_,
        route_stats_context_.has_value() ? route_stats_context_->statName()
                                         : config_->empty_stat_name_,
        config_->zone_name_,
        upstream_zone,
        is_canary};

    Http::CodeStats& code_stats = httpContext().codeStats();
    code_stats.chargeResponseStat(info, exclude_http_code_stats_);

    if (alt_stat_prefix_ != nullptr) {
      Http::CodeStats::ResponseStatInfo alt_info{config_->scope_,
                                                 cluster_->statsScope(),
                                                 alt_stat_prefix_->statName(),
                                                 response_status_code,
                                                 internal_request,
                                                 config_->empty_stat_name_,
                                                 config_->empty_stat_name_,
                                                 config_->empty_stat_name_,
                                                 config_->zone_name_,
                                                 upstream_zone,
                                                 is_canary};
      code_stats.chargeResponseStat(alt_info, exclude_http_code_stats_);
    }

    if (dropped) {
      cluster_->loadReportStats().upstream_rq_dropped_.inc();
    }
    if (upstream_host && Http::CodeUtility::is5xx(response_status_code)) {
      Upstream::HostUtility::chargeRequestError(*upstream_host);
    }
  }
}

void Filter::chargeUpstreamCode(Http::Code code, Upstream::HostDescriptionOptConstRef upstream_host,
                                bool dropped) {
  const uint64_t response_status_code = enumToInt(code);
  const auto fake_response_headers = Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
      {{Http::Headers::get().Status, std::to_string(response_status_code)}});
  chargeUpstreamCode(response_status_code, *fake_response_headers, upstream_host, dropped);
}

Http::FilterHeadersStatus Filter::checkStrictHeaders(const Http::RequestHeaderMap& headers) {
  auto handle_invalid_header =
      [this](const FilterUtility::StrictHeaderChecker::HeaderCheckResult& res) {
        callbacks_->streamInfo().setResponseFlag(
            StreamInfo::CoreResponseFlag::InvalidEnvoyRequestHeaders);
        const std::string body =
            fmt::format("invalid header '{}' with value '{}'", res.entry_->key().getStringView(),
                        res.entry_->value().getStringView());
        const std::string details =
            absl::StrCat(StreamInfo::ResponseCodeDetails::get().InvalidEnvoyRequestHeaders, "{",
                         StringUtil::replaceAllEmptySpace(res.entry_->key().getStringView()), "}");
        callbacks_->sendLocalReply(Http::Code::BadRequest, body, modify_headers_, std::nullopt,
                                   details);
        return Http::FilterHeadersStatus::StopIteration;
      };

  if (config_->envoy_upstream_rq_timeout_ms_) {
    const auto res =
        FilterUtility::StrictHeaderChecker::isInteger(headers.EnvoyUpstreamRequestTimeoutMs());
    if (!res.valid_) {
      return handle_invalid_header(res);
    }
  }
  if (config_->envoy_upstream_rq_per_try_timeout_ms_) {
    const auto res = FilterUtility::StrictHeaderChecker::isInteger(
        headers.EnvoyUpstreamRequestPerTryTimeoutMs());
    if (!res.valid_) {
      return handle_invalid_header(res);
    }
  }
  if (config_->envoy_max_retries_) {
    const auto res = FilterUtility::StrictHeaderChecker::isInteger(headers.EnvoyMaxRetries());
    if (!res.valid_) {
      return handle_invalid_header(res);
    }
  }
  if (config_->envoy_retry_on_) {
    const auto res = FilterUtility::StrictHeaderChecker::hasValidRetryFields(
        headers.EnvoyRetryOn(), &Router::RetryStateImpl::parseRetryOn);
    if (!res.valid_) {
      return handle_invalid_header(res);
    }
  }
  if (config_->envoy_retry_grpc_on_) {
    const auto res = FilterUtility::StrictHeaderChecker::hasValidRetryFields(
        headers.EnvoyRetryGrpcOn(), &Router::RetryStateImpl::parseRetryGrpcOn);
    if (!res.valid_) {
      return handle_invalid_header(res);
    }
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool end_stream) {
  downstream_headers_ = &headers;

  // Initialize the `modify_headers_` function that will be used to modify the response headers for
  // all upstream responses or local responses.
  modify_headers_ = [this](Http::ResponseHeaderMap& headers) {
    if (route_entry_ == nullptr) {
      return;
    }

    if (modify_headers_from_upstream_lb_) {
      modify_headers_from_upstream_lb_(headers);
    }

    if (attempt_count_ > 0 && route_entry_->includeAttemptCountInResponse()) {
      // This header is added without checking for config_->suppress_envoy_headers_ to mirror what
      // is done for upstream requests.
      headers.setEnvoyAttemptCount(attempt_count_);
    }

    if (retry_state_) {
      retry_state_->onResponseHeaders(headers, callbacks_->streamInfo());
    }
  };

  // TODO: Maybe add a filter API for this.
  grpc_request_ = Grpc::Common::isGrpcRequestHeaders(headers);
  exclude_http_code_stats_ = grpc_request_ && config_->suppress_grpc_request_failure_code_stats_;

  // Only increment rq total stat if we actually decode headers here. This does not count requests
  // that get handled by earlier filters.
  stats_.rq_total_.inc();

  // Determine if there is a route entry or a direct response for the request.
  route_ = callbacks_->routeSharedPtr();
  if (!route_) {
    stats_.no_route_.inc();
    ENVOY_STREAM_LOG(debug, "no route match for URL '{}'", *callbacks_, headers.getPathValue());

    callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::NoRouteFound);
    callbacks_->sendLocalReply(Http::Code::NotFound, "", nullptr, std::nullopt,
                               StreamInfo::ResponseCodeDetails::get().RouteNotFound);
    return Http::FilterHeadersStatus::StopIteration;
  }

  // Determine if there is a direct response for the request.
  const auto* direct_response = route_->directResponseEntry();
  if (direct_response != nullptr) {
    stats_.rq_direct_response_.inc();
    direct_response->rewritePathHeader(headers, !config_->suppress_envoy_headers_);
    std::string body;
    absl::string_view direct_response_body = direct_response->formatBody(
        (downstream_headers_ == nullptr) ? *Http::StaticEmptyHeaders::get().request_headers
                                         : *downstream_headers_,
        *Http::StaticEmptyHeaders::get().response_headers, callbacks_->streamInfo(), body);

    callbacks_->sendLocalReply(
        direct_response->responseCode(), direct_response_body,
        [this, direct_response](Http::ResponseHeaderMap& response_headers) -> void {
          std::string new_uri;
          ASSERT(downstream_headers_ != nullptr);
          if (downstream_headers_->Path()) {
            new_uri = direct_response->newUri(*downstream_headers_, callbacks_->streamInfo());
          }
          // See https://tools.ietf.org/html/rfc7231#section-7.1.2.
          const auto add_location =
              direct_response->responseCode() == Http::Code::Created ||
              Http::CodeUtility::is3xx(enumToInt(direct_response->responseCode()));
          if (!new_uri.empty() && add_location) {
            response_headers.addReferenceKey(Http::Headers::get().Location, new_uri);
          }
          const Formatter::Context formatter_context(downstream_headers_, &response_headers, {}, {},
                                                     {}, &callbacks_->activeSpan());
          direct_response->finalizeResponseHeaders(response_headers, formatter_context,
                                                   callbacks_->streamInfo());
          // Apply content_type from body_format if configured.
          const absl::string_view content_type = direct_response->responseContentType();
          if (!content_type.empty()) {
            response_headers.setReferenceKey(Http::Headers::get().ContentType, content_type);
          }
        },
        std::nullopt, StreamInfo::ResponseCodeDetails::get().DirectResponse);
    return Http::FilterHeadersStatus::StopIteration;
  }

  // A route entry matches for the request.
  route_entry_ = route_->routeEntry();
  // Store buffer limits from the route entry.
  // The requestBodyBufferLimit() method handles both legacy per_request_buffer_limit_bytes
  // and new request_body_buffer_limit configurations automatically.
  request_body_buffer_limit_ = route_entry_->requestBodyBufferLimit();
  Upstream::ThreadLocalCluster* cluster =
      config_->cm_.getThreadLocalCluster(route_entry_->clusterName());
  if (!cluster) {
    stats_.no_cluster_.inc();
    ENVOY_STREAM_LOG(debug, "unknown cluster '{}'", *callbacks_, route_entry_->clusterName());

    callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::NoClusterFound);
    callbacks_->sendLocalReply(route_entry_->clusterNotFoundResponseCode(), "", modify_headers_,
                               std::nullopt,
                               StreamInfo::ResponseCodeDetails::get().ClusterNotFound);
    return Http::FilterHeadersStatus::StopIteration;
  }
  cluster_ = cluster->info();

  // Set up stat prefixes, etc.
  request_vcluster_ = route_->virtualHost().virtualCluster(headers);
  if (request_vcluster_ != nullptr) {
    callbacks_->streamInfo().setVirtualClusterName(request_vcluster_->name());
  }
  route_stats_context_ = route_entry_->routeStatsContext();
  ENVOY_STREAM_LOG(debug, "cluster '{}' match for URL '{}'", *callbacks_,
                   route_entry_->clusterName(), headers.getPathValue());

  const Http::FilterHeadersStatus status = checkStrictHeaders(headers);
  if (status != Http::FilterHeadersStatus::Continue) {
    return status;
  }

  const Http::HeaderEntry* request_alt_name = headers.EnvoyUpstreamAltStatName();
  if (request_alt_name) {
    alt_stat_prefix_ = std::make_unique<Stats::StatNameDynamicStorage>(
        request_alt_name->value().getStringView(), config_->scope_.symbolTable());
    headers.removeEnvoyUpstreamAltStatName();
  }

  // See if we are supposed to immediately kill some percentage of this cluster's traffic.
  if (cluster_->maintenanceMode()) {
    callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow);
    chargeUpstreamCode(Http::Code::ServiceUnavailable, {}, true);
    callbacks_->sendLocalReply(
        Http::Code::ServiceUnavailable, "maintenance mode",
        [this](Http::ResponseHeaderMap& headers) {
          if (!config_->suppress_envoy_headers_) {
            headers.addReference(Http::Headers::get().EnvoyOverloaded,
                                 Http::Headers::get().EnvoyOverloadedValues.True);
          }
          // Note: append_cluster_info does not respect suppress_envoy_headers.
          modify_headers_(headers);
        },
        std::nullopt, StreamInfo::ResponseCodeDetails::get().MaintenanceMode);
    cluster_->trafficStats()->upstream_rq_maintenance_mode_.inc();
    return Http::FilterHeadersStatus::StopIteration;
  }

  // Support DROP_OVERLOAD config from control plane to drop certain percentage of traffic.
  if (checkDropOverload(*cluster)) {
    return Http::FilterHeadersStatus::StopIteration;
  }

  // If large request buffering is enabled and its size is more than current buffer limit, update
  // the buffer limit to a new larger value.
  uint64_t effective_buffer_limit = calculateEffectiveBufferLimit();
  if (effective_buffer_limit != std::numeric_limits<uint64_t>::max() &&
      effective_buffer_limit > callbacks_->bufferLimit()) {
    ENVOY_STREAM_LOG(debug, "Setting new filter manager buffer limit: {}", *callbacks_,
                     effective_buffer_limit);
    callbacks_->setBufferLimit(effective_buffer_limit);
  }

  // Increment the attempt count from 0 to 1 at the first upstream request.
  attempt_count_++;
  callbacks_->streamInfo().setAttemptCount(attempt_count_);

  // Set hedging params before finalizeRequestHeaders so timeout calculation is correct.
  hedging_params_ = FilterUtility::finalHedgingParams(*route_entry_, headers);

  // Calculate timeout and set x-envoy-expected-rq-timeout-ms before finalizeRequestHeaders.
  // This allows request_headers_to_add to reference the timeout header.
  timeout_ = FilterUtility::finalTimeout(*route_entry_, headers, !config_->suppress_envoy_headers_,
                                         grpc_request_, hedging_params_.hedge_on_per_try_timeout_,
                                         config_->respect_expected_rq_timeout_);

  // Set x-envoy-attempt-count before finalizeRequestHeaders so it can be referenced.
  include_attempt_count_in_request_ = route_entry_->includeAttemptCountInRequest();
  if (include_attempt_count_in_request_) {
    headers.setEnvoyAttemptCount(attempt_count_);
  }

  // Finalize request headers (host/path rewriting + request_headers_to_add) before host selection.
  // At this point, router-set headers (x-envoy-expected-rq-timeout-ms, x-envoy-attempt-count)
  // are already set, so request_headers_to_add can reference them and affect load balancing.
  const Formatter::Context formatter_context(&headers, {}, {}, {}, {}, &callbacks_->activeSpan());
  route_entry_->finalizeRequestHeaders(headers, formatter_context, callbacks_->streamInfo(),
                                       !config_->suppress_envoy_headers_);

  // Fetch a connection pool for the upstream cluster.
  updateUpstreamTransportSocketOptions(headers);

  if (auto downstream_connection = downstreamConnection(); downstream_connection != nullptr) {
    if (auto typed_state = downstream_connection->streamInfo()
                               .filterState()
                               .getDataReadOnly<Network::UpstreamSocketOptionsFilterState>(
                                   Network::UpstreamSocketOptionsFilterState::key());
        typed_state != nullptr) {
      auto downstream_options = typed_state->value();
      if (!upstream_options_) {
        upstream_options_ = std::make_shared<Network::Socket::Options>();
      }
      Network::Socket::appendOptions(upstream_options_, downstream_options);
    }
  }

  if (upstream_options_ && callbacks_->getUpstreamSocketOptions()) {
    Network::Socket::appendOptions(upstream_options_, callbacks_->getUpstreamSocketOptions());
  }

  callbacks_->streamInfo().downstreamTiming().setValue(
      "envoy.router.host_selection_start_ms",
      callbacks_->dispatcher().timeSource().monotonicTime());

  auto host_selection_response = cluster->chooseHost(this);
  if (!host_selection_response.cancelable ||
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.async_host_selection")) {
    if (host_selection_response.cancelable) {
      host_selection_response.cancelable->cancel();
    }

    GenericConnPoolPtr generic_conn_pool = createConnPoolOrHandleFailure(
        std::move(host_selection_response.host), cluster, host_selection_response.details,
        host_selection_response.failure_status);
    if (generic_conn_pool == nullptr) {
      return Http::FilterHeadersStatus::StopIteration;
    }

    // This branch handles the common case of synchronous host selection, as
    // well as handling unsupported asynchronous host selection by treating it
    // as host selection failure and calling sendNoHealthyUpstreamResponse.
    continueDecodeHeaders(headers, end_stream, std::move(generic_conn_pool));
    return Http::FilterHeadersStatus::StopIteration;
  }

  ENVOY_STREAM_LOG(debug, "Doing asynchronous host selection\n", *callbacks_);
  // Latch the cancel handle and call it in Filter::onDestroy to avoid any use-after-frees for cases
  // like stream timeout.
  host_selection_cancelable_ = std::move(host_selection_response.cancelable);
  // Configure a callback to be called on asynchronous host selection.
  on_host_selected_ = ([this, end_stream](GenericConnPoolPtr generic_conn_pool) -> void {
    // It should always be safe to call continueDecodeHeaders. In the case the
    // stream had a local reply before host selection completed,
    // the lookup should be canceled.
    const bool should_continue_decoding =
        continueDecodeHeaders(*downstream_headers_, end_stream, std::move(generic_conn_pool));
    // continueDecodeHeaders can itself send a local reply, in which case should_continue_decoding
    // should be false. If this is not the case, we can continue the filter chain due to successful
    // asynchronous host selection.
    if (should_continue_decoding) {
      ENVOY_STREAM_LOG(debug, "Continuing stream now that host resolution is complete\n",
                       *callbacks_);
      callbacks_->continueDecoding();
    } else if (!destroyed_) {
      ENVOY_STREAM_LOG(debug, "Aborting stream after host resolution is complete\n", *callbacks_);
    }
  });
  return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
}

// When asynchronous host selection is complete, call the pre-configured on_host_selected_function.
void Filter::onAsyncHostSelection(Upstream::HostConstSharedPtr&& host, std::string&& details) {
  ENVOY_STREAM_LOG(debug, "Completing asynchronous host selection [{}]\n", *callbacks_, details);
  std::unique_ptr<Upstream::AsyncHostSelectionHandle> local_scope =
      std::move(host_selection_cancelable_);

  // The cluster argument should always be nullptr here to force refetching the cluster because
  // the cluster may have been updated during the asynchronous host selection.
  GenericConnPoolPtr generic_conn_pool =
      createConnPoolOrHandleFailure(std::move(host), nullptr, details, std::nullopt);
  if (generic_conn_pool != nullptr) {
    on_host_selected_(std::move(generic_conn_pool));
  }
}

bool Filter::continueDecodeHeaders(Http::RequestHeaderMap& headers, bool end_stream,
                                   GenericConnPoolPtr generic_conn_pool) {
  ASSERT(generic_conn_pool != nullptr);
  Upstream::HostDescriptionConstSharedPtr host = generic_conn_pool->host();

  // If we've been instructed not to forward the request upstream, send an empty local response.
  if (auto* debug_config =
          callbacks_->streamInfo().filterState()->getDataReadOnly<DebugConfig>(DebugConfig::key());
      debug_config != nullptr && debug_config->do_not_forward_) {
    callbacks_->sendLocalReply(
        Http::Code::NoContent, "",
        [this](Http::ResponseHeaderMap& headers) {
          headers.addReference(Http::Headers::get().EnvoyNotForwarded, "true");
          modify_headers_(headers);
        },
        std::nullopt, "");
    return false;
  }

  if (callbacks_->shouldLoadShed()) {
    callbacks_->sendLocalReply(Http::Code::ServiceUnavailable, "envoy overloaded", modify_headers_,
                               std::nullopt, StreamInfo::ResponseCodeDetails::get().Overload);
    stats_.rq_overload_local_reply_.inc();
    return false;
  }

  // Handle additional header processing.
  const Http::HeaderEntry* header_max_stream_duration_entry =
      headers.EnvoyUpstreamStreamDurationMs();
  if (header_max_stream_duration_entry) {
    dynamic_max_stream_duration_ =
        FilterUtility::tryParseHeaderTimeout(*header_max_stream_duration_entry);
    headers.removeEnvoyUpstreamStreamDurationMs();
  }

  // If this header is set with any value, use an alternate response code on timeout.
  if (headers.EnvoyUpstreamRequestTimeoutAltResponse()) {
    timeout_response_code_ = Http::Code::NoContent;
    headers.removeEnvoyUpstreamRequestTimeoutAltResponse();
  }

  FilterUtility::setUpstreamScheme(
      headers, callbacks_->streamInfo().downstreamAddressProvider().sslConnection() != nullptr,
      host->transportSocketFactory().sslCtx() != nullptr,
      callbacks_->streamInfo().shouldSchemeMatchUpstream());

  // Ensure an http transport scheme is selected before continuing with decoding.
  ASSERT(headers.Scheme());

  const auto* effective_retry_policy = getEffectiveRetryPolicy();
  retry_state_ =
      createRetryState(*effective_retry_policy, headers, *cluster_, config_->factory_context_,
                       callbacks_->dispatcher(), route_entry_->priority());
  if (retry_state_ != nullptr) {
    // Cross-cluster retry is enabled only if the retry policy requests cluster refresh and hedging
    // is not active (hedging with cross-cluster retry is not supported).
    //
    // If the hedging policy is enabled, there would be multiple request attempts in parallel and
    // different clusters may be selected for different attempts. It would make the retry logic more
    // complicated.
    cross_cluster_retry_ = effective_retry_policy->refreshClusterOnRetry() &&
                           !hedging_params_.hedge_on_per_try_timeout_ &&
                           callbacks_->downstreamCallbacks().has_value();
  }

  absl::InlinedVector<std::reference_wrapper<const ShadowPolicy>, 2> active_shadow_policies;

  // Determine which shadow policies to use. It's possible that we don't do any shadowing due to
  // runtime keys. Also the method CONNECT doesn't support shadowing. Requests answered locally
  // before host selection never get here, so they are not counted in rq_sampled.
  const absl::string_view method = headers.getMethodValue();
  if (method != Http::Headers::get().MethodValues.Connect) {
    // Use cluster-level shadow policies if they are available (most specific wins).
    // If no cluster-level policies are configured, fall back to route-level policies.
    const auto& cluster_shadow_policies = cluster_->httpProtocolOptions().shadowPolicies();
    const auto& policies_to_evaluate =
        !cluster_shadow_policies.empty() ? cluster_shadow_policies : route_entry_->shadowPolicies();

    for (const auto& shadow_policy : policies_to_evaluate) {
      const auto& policy_ref = *shadow_policy;
      if (FilterUtility::shouldShadow(policy_ref, config_->runtime_, callbacks_->streamId())) {
        active_shadow_policies.push_back(std::cref(policy_ref));
        if (policy_ref.stats() != nullptr) {
          policy_ref.stats()->rq_sampled_.inc();
        }
      }
    }
  }

  std::unique_ptr<Http::RequestHeaderMapImpl> original_shadow_headers;
  if (!active_shadow_policies.empty()) {
    // We need to make a copy of the original request headers to avoid the content of the headers
    // being changed by UpstreamRequest::acceptHeadersFromRouter() and then being sent to the
    // shadow clusters.
    original_shadow_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>(headers);
  }

  ENVOY_STREAM_LOG(debug, "router decoding headers:\n{}", *callbacks_, headers);

  const bool can_send_early_data =
      route_entry_->earlyDataPolicy().allowsEarlyDataForRequest(*downstream_headers_);

  include_timeout_retry_header_in_request_ = route_->virtualHost().includeIsTimeoutRetryHeader();

  // Set initial HTTP/3 use based on the presence of HTTP/1.1 proxy config.
  // For retries etc, HTTP/3 usability may transition from true to false, but
  // will never transition from false to true.
  bool can_use_http3 =
      !transport_socket_options_ || !transport_socket_options_->http11ProxyInfo().has_value();
  maybeEnableUpstreamHalfClose(*generic_conn_pool);
  UpstreamRequestPtr upstream_request = std::make_unique<UpstreamRequest>(
      *this, std::move(generic_conn_pool), can_send_early_data, can_use_http3,
      static_cast<bool>(upstream_half_close_enabled_) /*enable_half_close*/);
  LinkedList::moveIntoList(std::move(upstream_request), upstream_requests_);
  if (end_stream) {
    downstream_end_stream_received_ = true;
  }
  upstream_requests_.front()->acceptHeadersFromRouter(end_stream);
  if (destroyed_) {
    return false;
  }

  // An upstream HTTP filter local reply that is not retried completes the downstream response and
  // cleans up the upstream request before acceptHeadersFromRouter() returns.
  const bool response_completed_by_upstream_local_reply = responseCompletedWithoutUpstreamRequest();

  // If the upstream HTTP filters dropped this request by sending a local reply, we should not
  // start any shadow streams since the request won't be proxied upstream.
  if (saw_local_reply_ || response_completed_by_upstream_local_reply ||
      (!upstream_requests_.empty() && upstream_requests_.front()->sentLocalReply())) {
    active_shadow_policies.clear();
  }

  // Forward the downstream request's dynamic ``envoy.lb`` metadata so subset load balancing on the
  // shadow cluster honors dynamically-set selectors, matching the main request path.
  std::optional<envoy::config::core::v3::Metadata> shadow_metadata;
  if (!active_shadow_policies.empty() &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.shadow_policy_inherit_dynamic_metadata")) {
    if (auto metadata = shadowDynamicMetadata(); !metadata.filter_metadata().empty()) {
      shadow_metadata = std::move(metadata);
    }
  }

  // Start the shadow streams.
  const size_t num_shadow_policies = active_shadow_policies.size();
  for (size_t i = 0; i < num_shadow_policies; ++i) {
    const auto& shadow_policy = active_shadow_policies[i].get();
    const std::optional<absl::string_view> shadow_cluster_name =
        getShadowCluster(shadow_policy, *downstream_headers_);
    if (!shadow_cluster_name.has_value()) {
      if (shadow_policy.stats() != nullptr) {
        shadow_policy.stats()->rq_no_cluster_.inc();
      }
      continue;
    }
    const bool last_policy = (i == num_shadow_policies - 1);
    std::unique_ptr<Http::RequestHeaderMapImpl> shadow_headers;
    if (last_policy) {
      // For the last shadow policy, we can reuse the original headers to save a copy because
      // copy whole headers map is not cheap.
      shadow_headers = std::move(original_shadow_headers);
    } else {
      ASSERT(original_shadow_headers != nullptr);
      // NOLINTNEXTLINE(bugprone-use-after-move)
      shadow_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>(*original_shadow_headers);
    }
    if (shadow_policy.timeout().has_value() || shadow_policy.retryPolicy() != nullptr) {
      // With respect_expected_rq_timeout, the mirror's router would take its timeout from the
      // headers of the primary request, which may hold the primary's per try timeout, instead of
      // the timeout covering all the mirror attempts. The header mutations can still set them.
      shadow_headers->removeEnvoyExpectedRequestTimeoutMs();
      shadow_headers->removeEnvoyUpstreamRequestTimeoutMs();
    }
    applyShadowPolicyHeaders(shadow_policy, *shadow_headers);
    auto options =
        Http::AsyncClient::RequestOptions()
            .setTimeout(shadow_policy.timeout().value_or(timeout_.global_timeout_))
            .setParentSpan(callbacks_->activeSpan())
            .setChildSpanName("mirror")
            .setSampled(shadow_policy.traceSampled())
            .setIsShadow(true)
            .setIsShadowSuffixDisabled(shadow_policy.disableShadowHostSuffixAppend())
            .setBufferAccount(callbacks_->account())
            // Calculate effective buffer limit for shadow streams using the same logic as main
            // request. A buffer limit of 1 is set in the case that the effective limit == 0,
            // because a buffer limit of zero on async clients is interpreted as no buffer limit.
            .setBufferLimit([this]() -> uint64_t {
              const uint64_t effective_limit = calculateEffectiveBufferLimit();
              return effective_limit == 0 ? 1 : effective_limit;
            }())
            .setDiscardResponseBody(true)
            .setFilterConfig(config_)
            .setParentContext(Http::AsyncClient::ParentContext{&callbacks_->streamInfo()});
    if (shadow_policy.retryPolicy() != nullptr) {
      // TODO(wdauchy): share the body with the primary's buffer, e.g. via ref-counted read-only
      // slices, instead of a copy per mirror.
      options.setRetryPolicy(shadow_policy.retryPolicy()).setBufferBodyForRetry(!end_stream);
    }

    // The last policy can move the metadata since no later policy needs it.
    if (shadow_metadata.has_value()) {
      if (last_policy) {
        options.setMetadata(std::move(*shadow_metadata));
      } else {
        options.setMetadata(*shadow_metadata);
      }
    }

    if (end_stream) {
      // This is a header-only request, and can be dispatched immediately to the shadow
      // without waiting.
      Http::RequestMessagePtr request(new Http::RequestMessageImpl(std::move(shadow_headers)));
      config_->shadowWriter().shadow(std::string(shadow_cluster_name.value()), std::move(request),
                                     options, shadow_policy.stats());
    } else {
      Http::AsyncClient::OngoingRequest* shadow_stream = config_->shadowWriter().streamingShadow(
          std::string(shadow_cluster_name.value()), std::move(shadow_headers), options,
          shadow_policy.stats());
      if (shadow_stream != nullptr) {
        ASSERT(std::find(shadow_streams_.begin(), shadow_streams_.end(), shadow_stream) ==
               shadow_streams_.end());
        shadow_streams_.push_back(shadow_stream);
        shadow_stream->setDestructorCallback(
            [this, shadow_stream]() { removeShadowStream(shadow_stream); });
        shadow_stream->setWatermarkCallbacks(watermark_callbacks_);
      }
    }
  }
  if (end_stream) {
    onRequestComplete();
  }

  // If this was called due to asynchronous host selection, the caller should continueDecoding
  // if and only if neither the router nor an upstream HTTP filter sent a local reply that
  // completed the response.
  return !saw_local_reply_ &&
         (!response_completed_by_upstream_local_reply || upstream_half_close_enabled_);
}

GenericConnPoolPtr Filter::createConnPool(Upstream::ThreadLocalCluster& cluster,
                                          const Upstream::HostConstSharedPtr& host) {
  GenericConnPoolFactory* factory = nullptr;
  ProtobufTypes::MessagePtr message;
  if (cluster_->upstreamConfig().has_value()) {
    factory = Envoy::Config::Utility::getFactory<GenericConnPoolFactory>(
        cluster_->upstreamConfig().ref());
    ENVOY_BUG(factory != nullptr,
              fmt::format("invalid factory type '{}', failing over to default upstream",
                          cluster_->upstreamConfig().ref().DebugString()));
    if (!cluster_->upstreamConfig()->typed_config().value().empty()) {
      message = Envoy::Config::Utility::translateToFactoryConfig(
          *cluster_->upstreamConfig(), config_->factory_context_.messageValidationVisitor(),
          *factory);
    }
  }
  if (!factory) {
    factory = &config_->router_context_.genericConnPoolFactory();
  }

  if (!message) {
    message = factory->createEmptyConfigProto();
  }

  using UpstreamProtocol = Envoy::Router::GenericConnPoolFactory::UpstreamProtocol;
  UpstreamProtocol upstream_protocol = UpstreamProtocol::HTTP;
  if (route_entry_->connectConfig().has_value()) {
    auto method = downstream_headers_->getMethodValue();
    if (Http::HeaderUtility::isConnectUdpRequest(*downstream_headers_)) {
      upstream_protocol = UpstreamProtocol::UDP;
    } else if (method == Http::Headers::get().MethodValues.Connect ||
               (route_entry_->connectConfig()->allow_post() &&
                method == Http::Headers::get().MethodValues.Post)) {
      // Allow POST for proxying raw TCP if it is configured.
      upstream_protocol = UpstreamProtocol::TCP;
    }
  }

  return factory->createGenericConnPool(host, cluster, upstream_protocol, route_entry_->priority(),
                                        callbacks_->streamInfo().protocol(), this, *message);
}

void Filter::maybeEnableUpstreamHalfClose(const GenericConnPool& conn_pool) {
  if (upstream_half_close_enabled_ || !conn_pool.supportsIndependentHalfClose() ||
      !Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tcp_tunnel_allow_upstream_half_close")) {
    return;
  }
  // HTTP/1 can only signal the end of a CONNECT response by closing the connection.
  const std::optional<Http::Protocol> downstream_protocol = callbacks_->streamInfo().protocol();
  if (!downstream_protocol.has_value() || *downstream_protocol < Http::Protocol::Http2) {
    return;
  }
  // The downstream stream must enable it too, or it closes when the response completes.
  OptRef<Http::DownstreamStreamFilterCallbacks> downstream_callbacks =
      callbacks_->downstreamCallbacks();
  if (!downstream_callbacks.has_value()) {
    return;
  }
  downstream_callbacks->enableHalfClose();
  upstream_half_close_enabled_ = true;
}

void Filter::removeShadowStream(Http::AsyncClient::OngoingRequest* shadow_stream) {
  auto it = std::find(shadow_streams_.begin(), shadow_streams_.end(), shadow_stream);
  if (it != shadow_streams_.end()) {
    *it = shadow_streams_.back();
    shadow_streams_.pop_back();
  }
}

GenericConnPoolPtr Filter::createConnPoolOrHandleFailure(Upstream::HostConstSharedPtr host,
                                                         Upstream::ThreadLocalCluster* cluster,
                                                         absl::string_view selection_details,
                                                         std::optional<Http::Code> failure_status) {
  callbacks_->streamInfo().downstreamTiming().setValue(
      "envoy.router.host_selection_end_ms", callbacks_->dispatcher().timeSource().monotonicTime());

  GenericConnPoolPtr generic_conn_pool;
  if (host != nullptr) {
    if (cluster == nullptr) {
      // Refetch the cluster because the cluster may be deleted/updated during the asynchronous host
      // selection.
      cluster = config_->cm_.getThreadLocalCluster(host->cluster().name());
    }
    if (cluster != nullptr) {
      generic_conn_pool = createConnPool(*cluster, host);
    }
  }

  if (generic_conn_pool == nullptr) {
    sendNoHealthyUpstreamResponse(selection_details, failure_status);
    cleanup();
    return nullptr;
  }

  return generic_conn_pool;
}

void Filter::sendNoHealthyUpstreamResponse(absl::string_view optional_details,
                                           std::optional<Http::Code> failure_status) {
  const Http::Code status_code = failure_status.value_or(Http::Code::ServiceUnavailable);
  callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream);
  chargeUpstreamCode(status_code, {}, false);
  completeRetry();
  absl::string_view details = optional_details.empty()
                                  ? StreamInfo::ResponseCodeDetails::get().NoHealthyUpstream
                                  : optional_details;
  callbacks_->sendLocalReply(status_code, "no healthy upstream", modify_headers_, std::nullopt,
                             details);
}

uint64_t Filter::calculateEffectiveBufferLimit() const {
  // Use requestBodyBufferLimit() method which handles both legacy and new
  // configurations. If no buffer limit is configured, fall back to connection limit.
  if (request_body_buffer_limit_ != std::numeric_limits<uint64_t>::max()) {
    return request_body_buffer_limit_;
  }

  // If no route-level buffer limit is set, use the stream buffer limit.
  const uint32_t current_stream_limit = callbacks_->bufferLimit();
  if (current_stream_limit != 0) {
    return static_cast<uint64_t>(current_stream_limit);
  }

  // If no limits are set at all, return unlimited.
  return std::numeric_limits<uint64_t>::max();
}

bool Filter::isEarlyConnectData() {
  return reject_early_connect_data_enabled_ && downstream_headers_ != nullptr &&
         Http::HeaderUtility::isConnect(*downstream_headers_) && !downstream_response_started_;
}

Http::FilterDataStatus Filter::decodeData(Buffer::Instance& data, bool end_stream) {
  if (data.length() > 0 && isEarlyConnectData()) {
    callbacks_->sendLocalReply(Http::Code::BadRequest, "", nullptr, std::nullopt,
                               StreamInfo::ResponseCodeDetails::get().EarlyConnectData);
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }
  // upstream_requests_.size() cannot be > 1 because that only happens when a per
  // try timeout occurs with hedge_on_per_try_timeout enabled but the per
  // try timeout timer is not started until onRequestComplete(). It could be zero
  // if the first request attempt has already failed and a retry is waiting for
  // a backoff timer..
  ASSERT(upstream_requests_.size() <= 1);

  const bool retry_enabled = !retry_complete_ && retry_state_ && retry_state_->enabled();
  const bool redirect_enabled = route_entry_ && route_entry_->internalRedirectPolicy().enabled();
  const bool disable_body_buffering = callbacks_->streamInfo().shouldDisableRequestBodyBuffering();
  const uint64_t effective_buffer_limit = calculateEffectiveBufferLimit();

  if (disable_body_buffering && data.length() > 0) {
    skipped_request_body_buffering_ = true;
  }

  bool buffering = !disable_body_buffering && (retry_enabled || redirect_enabled) &&
                   (!request_buffer_overflowed_) && !responseCompletedWithoutUpstreamRequest();

  // Check if we would exceed buffer limits, regardless of current buffering state
  // This ensures error details are set even if retry state was cleared due to upstream reset.
  // When an upstream filter (e.g. the buffer filter) has already buffered all data,
  // the decoding buffer and `data` may be the same object. Avoid double-counting in that case.
  const Buffer::Instance* decoding_buffer = callbacks_->decodingBuffer();
  const uint64_t payload_length =
      (decoding_buffer != &data) ? getLength(decoding_buffer) + data.length() : data.length();
  const bool would_exceed_buffer = (payload_length > effective_buffer_limit);

  // Handle buffer overflow.
  if (buffering && would_exceed_buffer) {
    ENVOY_LOG(debug,
              "The request payload has at least {} bytes data which exceeds buffer limit {}. "
              "Giving up on buffering.",
              payload_length, effective_buffer_limit);
    cluster_->trafficStats()->retry_or_shadow_abandoned_.inc();
    completeRetry();
    ENVOY_LOG(debug, "retry or redirect buffer overflow: skipping buffering");
    buffering = false;
    request_buffer_overflowed_ = true;

    // Only send local reply and cleanup if we're in a retry waiting state (no active upstream
    // requests). If there are active upstream requests, let the normal upstream failure handling
    // take precedence.
    if (upstream_requests_.empty()) {
      ENVOY_LOG(debug, "retry or redirect buffer overflow: No upstream requests, resetting and "
                       "calling cleanup()");
      resetAll();
      cleanup();
      callbacks_->streamInfo().setResponseCodeDetails(
          StreamInfo::ResponseCodeDetails::get().RequestPayloadExceededRetryBufferLimit);
      callbacks_->sendLocalReply(
          Http::Code::InsufficientStorage, "exceeded request buffer limit while retrying upstream",
          modify_headers_, std::nullopt,
          StreamInfo::ResponseCodeDetails::get().RequestPayloadExceededRetryBufferLimit);
      return Http::FilterDataStatus::StopIterationNoBuffer;
    } else {
      ENVOY_LOG(debug,
                "retry or redirect buffer overflow: Upstream requests exist, deferring to normal "
                "upstream failure handling");
    }
  }

  // Retries and redirects may have been given up on overflow above, or since the last frame, e.g.
  // once the response started.
  if (!buffering) {
    dropKeptBody(decoding_buffer, data);
  }

  for (auto* shadow_stream : shadow_streams_) {
    if (end_stream) {
      shadow_stream->removeDestructorCallback();
      shadow_stream->removeWatermarkCallbacks();
    }
    Buffer::OwnedImpl copy(data);
    shadow_stream->sendData(copy, end_stream);
  }
  if (end_stream) {
    shadow_streams_.clear();
    downstream_end_stream_received_ = true;
  }
  if (buffering) {
    if (!upstream_requests_.empty()) {
      Buffer::OwnedImpl copy(data);
      upstream_requests_.front()->acceptDataFromRouter(copy, end_stream);
      if (destroyed_) {
        return Http::FilterDataStatus::StopIterationNoBuffer;
      }
    }

    if (responseCompletedWithoutUpstreamRequest()) {
      // An upstream HTTP filter local reply completed the response during acceptDataFromRouter().
      // Drop any body buffered on earlier frames instead of keeping this frame.
      dropKeptBody(callbacks_->decodingBuffer(), data);
    } else {
      // If we are potentially going to retry or redirect this request we need to buffer.
      // This will not cause the connection manager to 413 because before we hit the
      // buffer limit we give up on retries and buffering. We must buffer using addDecodedData()
      // so that all buffered data is available by the time we do request complete processing and
      // potentially shadow. Additionally, we can't do a copy here because there's a check down
      // this stack for whether `data` is the same buffer as already buffered data.
      const uint64_t length_before_keeping = getLength(callbacks_->decodingBuffer());
      callbacks_->addDecodedData(data, true);
      kept_body_length_ += getLength(callbacks_->decodingBuffer()) - length_before_keeping;
    }
  } else {
    if (!upstream_requests_.empty()) {
      upstream_requests_.front()->acceptDataFromRouter(data, end_stream);
      // An upstream HTTP filter local reply can reset or complete the downstream stream and
      // destroy this filter before acceptDataFromRouter() returns.
      if (destroyed_) {
        return Http::FilterDataStatus::StopIterationNoBuffer;
      }
    } else if (!responseCompletedWithoutUpstreamRequest()) {
      // not buffering any data for retry, shadow, and internal redirect, and there will be
      // no more upstream request, abort the request and clean up.
      cleanup();
      callbacks_->sendLocalReply(
          Http::Code::ServiceUnavailable,
          "upstream is closed prematurely during decoding data from downstream", modify_headers_,
          std::nullopt, StreamInfo::ResponseCodeDetails::get().EarlyUpstreamReset);
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
  }

  if (end_stream) {
    onRequestComplete();
  }

  return Http::FilterDataStatus::StopIterationNoBuffer;
}

void Filter::dropKeptBody(const Buffer::Instance* decoding_buffer, const Buffer::Instance& data) {
  // Nothing reads the kept body once retries and redirects are given up, so drop it to release its
  // buffer accounting. Otherwise, with per-filter buffers, it keeps the stream buffer total above
  // the low watermark and downstream reads may never resume. The guard is read separately from the
  // filter manager, so only drop the body while the decoding buffer holds exactly what the router
  // kept: with the shared buffer it may also hold the data of other filters. Skip it if the current
  // frame is the decoding buffer itself, since the frame still has to be forwarded upstream.
  if (!drop_kept_body_ || kept_body_length_ == 0 || decoding_buffer == nullptr ||
      decoding_buffer == &data || decoding_buffer->length() != kept_body_length_) {
    return;
  }
  kept_body_length_ = 0;
  callbacks_->modifyDecodingBuffer([](Buffer::Instance& buffer) { buffer.drain(buffer.length()); });
}

Http::FilterTrailersStatus Filter::decodeTrailers(Http::RequestTrailerMap& trailers) {
  ENVOY_STREAM_LOG(debug, "router decoding trailers:\n{}", *callbacks_, trailers);

  std::unique_ptr<Http::RequestTrailerMapImpl> original_shadow_trailer;
  if (!shadow_streams_.empty()) {
    original_shadow_trailer = Http::createHeaderMap<Http::RequestTrailerMapImpl>(trailers);
  }

  // upstream_requests_.size() cannot be > 1 because that only happens when a per
  // try timeout occurs with hedge_on_per_try_timeout enabled but the per
  // try timeout timer is not started until onRequestComplete(). It could be zero
  // if the first request attempt has already failed and a retry is waiting for
  // a backoff timer.
  ASSERT(upstream_requests_.size() <= 1);
  downstream_trailers_ = &trailers;
  downstream_end_stream_received_ = true;
  if (!upstream_requests_.empty()) {
    upstream_requests_.front()->acceptTrailersFromRouter(trailers);
    // An upstream HTTP filter local reply can reset or complete the downstream stream and destroy
    // this filter before acceptTrailersFromRouter() returns.
    if (destroyed_) {
      return Http::FilterTrailersStatus::StopIteration;
    }
  }

  const size_t shadow_count = shadow_streams_.size();
  for (size_t i = 0; i < shadow_count; ++i) {
    auto* shadow_stream = shadow_streams_[i];

    shadow_stream->removeDestructorCallback();
    shadow_stream->removeWatermarkCallbacks();

    std::unique_ptr<Http::RequestTrailerMapImpl> shadow_trailer;
    if (i == shadow_count - 1) {
      // For the last shadow stream, we can reuse the original trailers to save a copy because
      // copy whole trailers map is not cheap.
      shadow_trailer = std::move(original_shadow_trailer);
    } else {
      ASSERT(original_shadow_trailer != nullptr);
      // NOLINTNEXTLINE(bugprone-use-after-move)
      shadow_trailer = Http::createHeaderMap<Http::RequestTrailerMapImpl>(*original_shadow_trailer);
    }
    ASSERT(shadow_trailer != nullptr);
    shadow_stream->captureAndSendTrailers(std::move(shadow_trailer));
  }
  shadow_streams_.clear();

  onRequestComplete();
  return Http::FilterTrailersStatus::StopIteration;
}

Http::FilterMetadataStatus Filter::decodeMetadata(Http::MetadataMap& metadata_map) {
  Http::MetadataMapPtr metadata_map_ptr = std::make_unique<Http::MetadataMap>(metadata_map);
  if (!upstream_requests_.empty()) {
    // TODO(soya3129): Save metadata for retry, redirect and shadowing case.
    upstream_requests_.front()->acceptMetadataFromRouter(std::move(metadata_map_ptr));
  }
  return Http::FilterMetadataStatus::Continue;
}

void Filter::setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) {
  callbacks_ = &callbacks;
  watermark_callbacks_.setDecoderFilterCallbacks(callbacks_);
}

void Filter::cleanup() {
  // All callers of cleanup() should have cleaned out the upstream_requests_
  // list as appropriate.
  ASSERT(upstream_requests_.empty());

  ENVOY_LOG(debug, "Executing cleanup(): completing retry state and disabling timers");
  completeRetry();
  if (response_timeout_) {
    response_timeout_->disableTimer();
    response_timeout_.reset();
  }
}

std::optional<absl::string_view> Filter::getShadowCluster(const ShadowPolicy& policy,
                                                          const Http::HeaderMap& headers) const {
  if (!policy.cluster().empty()) {
    return policy.cluster();
  } else {
    ASSERT(!policy.clusterHeader().get().empty());
    const auto entry = headers.get(policy.clusterHeader());
    if (!entry.empty() && !entry[0]->value().empty()) {
      return entry[0]->value().getStringView();
    }
    ENVOY_STREAM_LOG(debug, "There is no cluster name in header: {}", *callbacks_,
                     policy.clusterHeader());
    return std::nullopt;
  }
}

envoy::config::core::v3::Metadata Filter::shadowDynamicMetadata() const {
  envoy::config::core::v3::Metadata metadata;

  // Precedence matches metadataMatchCriteria(): connection metadata first, then request metadata
  // merged on top so request-level values win.
  const auto* downstream_conn = downstreamConnection();
  if (downstream_conn != nullptr) {
    const auto& connection_fm = downstream_conn->streamInfo().dynamicMetadata().filter_metadata();
    if (const auto it = connection_fm.find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
        it != connection_fm.end()) {
      (*metadata.mutable_filter_metadata())[Envoy::Config::MetadataFilters::get().ENVOY_LB] =
          it->second;
    }
  }

  const auto& request_fm = callbacks_->streamInfo().dynamicMetadata().filter_metadata();
  if (const auto it = request_fm.find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
      it != request_fm.end()) {
    (*metadata.mutable_filter_metadata())[Envoy::Config::MetadataFilters::get().ENVOY_LB].MergeFrom(
        it->second);
  }

  return metadata;
}

void Filter::applyShadowPolicyHeaders(const ShadowPolicy& shadow_policy,
                                      Http::RequestHeaderMap& headers) const {
  const Envoy::Formatter::Context formatter_context{&headers};
  shadow_policy.headerEvaluator().evaluateHeaders(headers, formatter_context,
                                                  callbacks_->streamInfo());

  if (!shadow_policy.hostRewriteLiteral().empty()) {
    headers.setHost(shadow_policy.hostRewriteLiteral());
  }
}

void Filter::setupRouteTimeoutForWebsocketUpgrade() {
  // Set up the route timeout early for websocket upgrades, since the upstream request
  // will be paused waiting for the upgrade response and we need the timeout active.
  if (!response_timeout_ && timeout_.global_timeout_.count() > 0) {
    Event::Dispatcher& dispatcher = callbacks_->dispatcher();
    response_timeout_ = dispatcher.createTimer([this]() -> void { onResponseTimeout(); });
    response_timeout_->enableTimer(timeout_.global_timeout_);
  }
}

void Filter::disableRouteTimeoutForWebsocketUpgrade() {
  // Disable the route timeout after websocket upgrade completes successfully
  // to prevent timeout from firing after the upgrade is done.
  if (response_timeout_) {
    response_timeout_->disableTimer();
    response_timeout_.reset();
  }
}

void Filter::onRequestComplete() {
  // This should be called exactly once, when the downstream request has been received in full.
  ASSERT(!downstream_end_stream_);
  downstream_end_stream_ = true;
  Event::Dispatcher& dispatcher = callbacks_->dispatcher();
  downstream_request_complete_time_ = dispatcher.timeSource().monotonicTime();

  // Possible that we got an immediate reset. An upstream HTTP filter local reply on the last
  // request frame can also be retried synchronously, leaving no upstream request but a pending
  // retry. A retry waiting for its backoff timer still needs the global timeout, which
  // continueDoRetry() does not arm. completeRetry() cancels the backoff timer but does not clear
  // pending_retries_, hence the retry_complete_ check.
  if (!upstream_requests_.empty() || (pending_retries_ > 0 && !retry_complete_)) {
    // Even if we got an immediate reset, we could still shadow, but that is a riskier change and
    // seems unnecessary right now.
    if (timeout_.global_timeout_.count() > 0 && !response_timeout_) {
      response_timeout_ = dispatcher.createTimer([this]() -> void { onResponseTimeout(); });
      response_timeout_->enableTimer(timeout_.global_timeout_);
    }

    for (auto& upstream_request : upstream_requests_) {
      if (upstream_request->createPerTryTimeoutOnRequestComplete()) {
        upstream_request->setupPerTryTimeout();
      }
    }
  }
}

void Filter::onDestroy() {
  destroyed_ = true;
  // Cancel any in-flight host selection
  if (host_selection_cancelable_) {
    host_selection_cancelable_->cancel();
  }

  // Reset any in-flight upstream requests.
  resetAll();

  // Unregister from shadow stream notifications and cancel active streams.
  for (auto* shadow_stream : shadow_streams_) {
    shadow_stream->removeDestructorCallback();
    shadow_stream->removeWatermarkCallbacks();
    shadow_stream->cancel();
  }
  // The filter can be destroyed while decodeData() or decodeTrailers() is on the stack. Clear the
  // list so that they do not touch the cancelled streams again.
  shadow_streams_.clear();

  cleanup();
  retry_state_.reset();
}

void Filter::onResponseTimeout() {
  ENVOY_STREAM_LOG(debug, "upstream timeout", *callbacks_);

  // Reset any upstream requests that are still in flight.
  while (!upstream_requests_.empty()) {
    UpstreamRequestPtr upstream_request =
        upstream_requests_.back()->removeFromList(upstream_requests_);

    // We want to record the upstream timeouts and increase the stats counters in all the cases.
    // For example, we also want to record the stats in the case of BiDi streaming APIs where we
    // might have already seen the headers. An upstream HTTP filter local reply never reached the
    // upstream host, so do not attribute a timeout to the host or cluster when an encoder filter
    // pauses that local reply until the route timeout fires.
    if (!upstream_request->sentLocalReply()) {
      cluster_->trafficStats()->upstream_rq_timeout_.inc();
      if (request_vcluster_) {
        request_vcluster_->stats().upstream_rq_timeout_.inc();
      }
      if (route_stats_context_.has_value()) {
        route_stats_context_->stats().upstream_rq_timeout_.inc();
      }

      if (upstream_request->upstreamHost()) {
        upstream_request->upstreamHost()->stats().rq_timeout_.inc();
      }

      if (upstream_request->awaitingHeaders()) {
        if (cluster_->timeoutBudgetStats().has_value()) {
          // Cancel firing per-try timeout information, because the per-try timeout did not come
          // into play when the global timeout was hit.
          upstream_request->recordTimeoutBudget(false);
        }

        // If this upstream request already hit a "soft" timeout, then it
        // already recorded a timeout into outlier detection. Don't do it again.
        if (!upstream_request->outlierDetectionTimeoutRecorded()) {
          updateOutlierDetection(timeoutResult(*upstream_request), *upstream_request,
                                 std::optional<uint64_t>(enumToInt(timeout_response_code_)));
        }

        chargeUpstreamAbort(timeout_response_code_, false, *upstream_request);
      }
    }
    upstream_request->resetStream();
  }

  onUpstreamTimeoutAbort(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout,
                         StreamInfo::ResponseCodeDetails::get().ResponseTimeout);
}

// Called when the per try timeout is hit but we didn't reset the request
// (hedge_on_per_try_timeout enabled).
void Filter::onSoftPerTryTimeout(UpstreamRequest& upstream_request) {
  ASSERT(!upstream_request.retried());
  // Track this as a timeout for outlier detection purposes even though we didn't
  // cancel the request yet and might get a 2xx later.
  updateOutlierDetection(timeoutResult(upstream_request), upstream_request,
                         std::optional<uint64_t>(enumToInt(timeout_response_code_)));
  upstream_request.outlierDetectionTimeoutRecorded(true);

  if (!downstream_response_started_ && !retry_complete_ && retry_state_ &&
      canRetryWithBodyBufferingState()) {
    RetryStatus retry_status = retry_state_->shouldHedgeRetryPerTryTimeout(
        [this, can_use_http3 = upstream_request.upstreamStreamOptions().can_use_http3_]() -> void {
          // Without any knowledge about what's going on in the connection pool, retry the request
          // with the safest settings which is no early data but keep using or not using alt-svc as
          // before. In this way, QUIC won't be falsely marked as broken.
          doRetry(/*can_send_early_data*/ false, can_use_http3, TimeoutRetry::Yes);
        });
    updateStatsOnNoRetry(retry_status);

    if (retry_status == RetryStatus::Yes) {
      runRetryOptionsPredicates(upstream_request);
      pending_retries_++;

      // Don't increment upstream_host->stats().rq_error_ here, we'll do that
      // later if 1) we hit global timeout or 2) we get bad response headers
      // back.
      upstream_request.retried(true);

      // TODO: cluster stat for hedge attempted.
    } else if (retry_status == RetryStatus::NoOverflow) {
      callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow);
    } else if (retry_status == RetryStatus::NoRetryLimitExceeded) {
      callbacks_->streamInfo().setResponseFlag(
          StreamInfo::CoreResponseFlag::UpstreamRetryLimitExceeded);
    }
  }
}

void Filter::onPerTryIdleTimeout(UpstreamRequest& upstream_request) {
  onPerTryTimeoutCommon(upstream_request,
                        cluster_->trafficStats()->upstream_rq_per_try_idle_timeout_,
                        StreamInfo::ResponseCodeDetails::get().UpstreamPerTryIdleTimeout);
}

void Filter::onPerTryTimeout(UpstreamRequest& upstream_request) {
  onPerTryTimeoutCommon(upstream_request, cluster_->trafficStats()->upstream_rq_per_try_timeout_,
                        StreamInfo::ResponseCodeDetails::get().UpstreamPerTryTimeout);
}

void Filter::onPerTryTimeoutCommon(UpstreamRequest& upstream_request, Stats::Counter& error_counter,
                                   const std::string& response_code_details) {
  if (hedging_params_.hedge_on_per_try_timeout_) {
    onSoftPerTryTimeout(upstream_request);
    return;
  }

  // UpstreamFilterManager::sendLocalReply() disables per-try timers and blocks re-arming them.
  ASSERT(!upstream_request.sentLocalReply());

  error_counter.inc();
  if (upstream_request.upstreamHost()) {
    upstream_request.upstreamHost()->stats().rq_timeout_.inc();
  }

  upstream_request.resetStream();

  updateOutlierDetection(timeoutResult(upstream_request), upstream_request,
                         std::optional<uint64_t>(enumToInt(timeout_response_code_)));

  if (maybeRetryReset(Http::StreamResetReason::LocalReset, upstream_request, TimeoutRetry::Yes)) {
    return;
  }

  chargeUpstreamAbort(timeout_response_code_, false, upstream_request);

  // Remove this upstream request from the list now that we're done with it.
  upstream_request.removeFromList(upstream_requests_);
  onUpstreamTimeoutAbort(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout,
                         response_code_details);
}

void Filter::onStreamMaxDurationReached(UpstreamRequest& upstream_request) {
  upstream_request.resetStream();

  if (maybeRetryReset(Http::StreamResetReason::LocalReset, upstream_request, TimeoutRetry::No)) {
    return;
  }

  upstream_request.removeFromList(upstream_requests_);
  cleanup();

  callbacks_->streamInfo().setResponseFlag(
      StreamInfo::CoreResponseFlag::UpstreamMaxStreamDurationReached);
  // Grab the const ref to call the const method of StreamInfo.
  const auto& stream_info = callbacks_->streamInfo();
  const bool downstream_decode_complete =
      stream_info.downstreamTiming().has_value() &&
      stream_info.downstreamTiming().value().get().lastDownstreamRxByteReceived().has_value();

  // sendLocalReply may instead reset the stream if downstream_response_started_ is true.
  callbacks_->sendLocalReply(
      Http::Utility::maybeRequestTimeoutCode(downstream_decode_complete),
      "upstream max stream duration reached", modify_headers_, std::nullopt,
      StreamInfo::ResponseCodeDetails::get().UpstreamMaxStreamDurationReached);
}

// Headers that an upstream HTTP filter encodes itself (for example an ext_proc immediate response)
// never pass through the codec bridge, which is what stamps the first response byte, so they say
// nothing about whether the host answered.
bool Filter::hostResponseStarted(UpstreamRequest& upstream_request) {
  return upstream_request.streamInfo()
      .upstreamInfo()
      ->upstreamTiming()
      .first_upstream_rx_byte_received_.has_value();
}

Upstream::Outlier::Result Filter::timeoutResult(UpstreamRequest& upstream_request) {
  if (!ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.outlier_split_local_origin_request_failures")) {
    return Upstream::Outlier::Result::LocalOriginTimeout;
  }
  // An alt-response timeout is an expected one (for example a long poll), so it stays connection
  // level, even for a CONNECT or upgrade without a body.
  if (timeout_response_code_ != Http::Code::GatewayTimeout) {
    return Upstream::Outlier::Result::LocalOriginTimeout;
  }
  // A request level failure needs the host to have received the whole request and not yet
  // answered. If no request byte reached the upstream (for example an upstream filter still holds
  // the request headers), or the last request byte hasn't been sent yet (for example an upstream
  // filter such as ext_proc still holds the request body), the host is still waiting on us. If the
  // first response byte already arrived (for example an upstream filter holds the response
  // headers), the host did answer. All of these count as connection level failures.
  const auto& timing = upstream_request.streamInfo().upstreamInfo()->upstreamTiming();
  if (!timing.first_upstream_tx_byte_sent_.has_value() ||
      timing.first_upstream_rx_byte_received_.has_value()) {
    return Upstream::Outlier::Result::LocalOriginTimeout;
  }
  // A CONNECT or upgrade request without a body sends only its headers and then waits for the
  // upstream to accept, so the last byte is not expected yet. If it declares a body, the router
  // holds that body until the upstream accepts, so a host that ignores the upgrade and waits for
  // the body is not at fault.
  bool waiting_for_accept = false;
  if (downstream_headers_ != nullptr) {
    const bool declares_body = downstream_headers_->TransferEncoding() != nullptr ||
                               (!downstream_headers_->getContentLengthValue().empty() &&
                                downstream_headers_->getContentLengthValue() != "0");
    waiting_for_accept = !declares_body && (downstream_headers_->getMethodValue() ==
                                                Http::Headers::get().MethodValues.Connect ||
                                            Http::Utility::isUpgrade(*downstream_headers_));
  }
  if (!waiting_for_accept && !timing.last_upstream_tx_byte_sent_.has_value()) {
    return Upstream::Outlier::Result::LocalOriginTimeout;
  }
  return Upstream::Outlier::Result::LocalOriginRequestTimeout;
}

void Filter::updateOutlierDetection(Upstream::Outlier::Result result,
                                    UpstreamRequest& upstream_request,
                                    std::optional<uint64_t> code) {
  if (upstream_request.upstreamHost()) {
    upstream_request.upstreamHost()->outlierDetector().putResult(result, code);
  }
}

void Filter::chargeUpstreamAbort(Http::Code code, bool dropped, UpstreamRequest& upstream_request) {
  if (downstream_response_started_) {
    if (upstream_request.grpcRqSuccessDeferred()) {
      Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
      stats_.rq_reset_after_downstream_response_started_.inc();
    }
  } else {
    Upstream::HostDescriptionOptConstRef upstream_host = upstream_request.upstreamHost();

    chargeUpstreamCode(code, upstream_host, dropped);
    // If we had non-5xx but still have been reset by backend or timeout before
    // starting response, we treat this as an error. We only get non-5xx when
    // timeout_response_code_ is used for code above, where this member can
    // assume values such as 204 (NoContent).
    if (upstream_host.has_value() && !Http::CodeUtility::is5xx(enumToInt(code))) {
      Upstream::HostUtility::chargeRequestError(*upstream_host);
    }
  }
}

void Filter::onUpstreamTimeoutAbort(StreamInfo::CoreResponseFlag response_flags,
                                    absl::string_view details) {
  Upstream::ClusterTimeoutBudgetStatsOptRef tb_stats = cluster()->timeoutBudgetStats();
  if (tb_stats.has_value()) {
    Event::Dispatcher& dispatcher = callbacks_->dispatcher();
    std::chrono::milliseconds response_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        dispatcher.timeSource().monotonicTime() - downstream_request_complete_time_);

    tb_stats->upstream_rq_timeout_budget_percent_used_.recordValue(
        FilterUtility::percentageOfTimeout(response_time, timeout_.global_timeout_));
  }

  const absl::string_view body =
      timeout_response_code_ == Http::Code::GatewayTimeout ? "upstream request timeout" : "";
  const std::optional<Grpc::Status::GrpcStatus> grpc_status =
      (grpc_request_ && Runtime::runtimeFeatureEnabled(
                            "envoy.reloadable_features.grpc_timeout_returns_deadline_exceeded"))
          ? std::make_optional(Grpc::Status::WellKnownGrpcStatus::DeadlineExceeded)
          : std::nullopt;
  onUpstreamAbort(timeout_response_code_, response_flags, body, false, details, grpc_status);
}

void Filter::onUpstreamAbort(Http::Code code, StreamInfo::CoreResponseFlag response_flags,
                             absl::string_view body, bool dropped, absl::string_view details,
                             std::optional<Grpc::Status::GrpcStatus> grpc_status) {
  // If we have not yet sent anything downstream, send a response with an appropriate status code.
  // Otherwise just reset the ongoing response.
  callbacks_->streamInfo().setResponseFlag(response_flags);

  // This will cancel any created retry timers while keeping retry_state_ alive until onDestroy()
  // so modify_headers_ can access it for both immediate and deferred local replies.
  cleanup();
  // sendLocalReply may instead reset the stream if downstream_response_started_ is true.
  callbacks_->sendLocalReply(
      code, body,
      [dropped, this](Http::ResponseHeaderMap& headers) {
        if (dropped && !config_->suppress_envoy_headers_) {
          headers.addReference(Http::Headers::get().EnvoyOverloaded,
                               Http::Headers::get().EnvoyOverloadedValues.True);
        }
        modify_headers_(headers);
      },
      grpc_status, details);
}

bool Filter::maybeRetryReset(Http::StreamResetReason reset_reason,
                             UpstreamRequest& upstream_request, TimeoutRetry is_timeout_retry) {
  // We don't retry if we already started the response, don't have a retry policy defined,
  // or if we've already retried this upstream request (currently only possible if a per
  // try timeout occurred and hedge_on_per_try_timeout is enabled).
  if (downstream_response_started_ || retry_complete_ || !retry_state_ ||
      upstream_request.retried() || !canRetryWithBodyBufferingState()) {
    return false;
  }
  RetryState::Http3Used was_using_http3 = RetryState::Http3Used::Unknown;
  if (upstream_request.hadUpstream()) {
    was_using_http3 = (upstream_request.streamInfo().protocol().has_value() &&
                       upstream_request.streamInfo().protocol().value() == Http::Protocol::Http3)
                          ? RetryState::Http3Used::Yes
                          : RetryState::Http3Used::No;
  }

  // If the current request in this router has sent data to the upstream, we consider the request
  // started.
  upstream_request_started_ |= upstream_request.streamInfo()
                                   .upstreamInfo()
                                   ->upstreamTiming()
                                   .first_upstream_tx_byte_sent_.has_value();

  const RetryStatus retry_status = retry_state_->shouldRetryReset(
      reset_reason, was_using_http3,
      [this, can_send_early_data = upstream_request.upstreamStreamOptions().can_send_early_data_,
       can_use_http3 = upstream_request.upstreamStreamOptions().can_use_http3_,
       is_timeout_retry](bool disable_http3) -> void {
        // This retry might be because of ConnectionFailure of 0-RTT handshake. In this case, though
        // the original request is retried with the same can_send_early_data setting, it will not be
        // sent as early data by the underlying connection pool grid.
        doRetry(can_send_early_data, disable_http3 ? false : can_use_http3, is_timeout_retry);
      },
      upstream_request_started_);
  updateStatsOnNoRetry(retry_status);

  if (retry_status == RetryStatus::Yes) {
    runRetryOptionsPredicates(upstream_request);
    pending_retries_++;

    if (upstream_request.upstreamHost()) {
      Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
    }

    auto request_ptr = upstream_request.removeFromList(upstream_requests_);
    callbacks_->dispatcher().deferredDelete(std::move(request_ptr));
    return true;
  } else if (retry_status == RetryStatus::NoOverflow) {
    callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow);
  } else if (retry_status == RetryStatus::NoRetryLimitExceeded) {
    callbacks_->streamInfo().setResponseFlag(
        StreamInfo::CoreResponseFlag::UpstreamRetryLimitExceeded);
  }

  return false;
}

void Filter::onUpstreamReset(Http::StreamResetReason reset_reason,
                             absl::string_view transport_failure_reason,
                             UpstreamRequest& upstream_request) {
  ENVOY_STREAM_LOG(debug, "upstream reset: reset reason: {}, transport failure reason: {}",
                   *callbacks_, Http::Utility::resetReasonToString(reset_reason),
                   transport_failure_reason);

  if (reset_reason == Http::StreamResetReason::RemoteResetNoError) {
    auto request_ptr = upstream_request.removeFromList(upstream_requests_);
    callbacks_->dispatcher().deferredDelete(std::move(request_ptr));
    if (numRequestsAwaitingHeaders() == 0 && pending_retries_ == 0) {
      if (downstream_response_started_) {
        // If the entire response, including `end_stream`, has already been sent, this will
        // be translated into `NO_ERROR` by the codec.
        callbacks_->resetStream(reset_reason, "");
      } else {
        // This shouldn't happen: RemoteResetNoError requires a complete upstream response,
        // which means headers were already forwarded, setting downstream_response_started_.
        // Handle defensively to avoid a downstream request hang.
        onUpstreamAbort(Http::Code::ServiceUnavailable,
                        StreamInfo::CoreResponseFlag::UpstreamRemoteReset, "", false,
                        StreamInfo::ResponseCodeDetails::get().EarlyUpstreamReset);
        IS_ENVOY_BUG("StreamResetReason::RemoteResetNoError should not be raised unless the entire "
                     "response was received already.");
      }
    }
    return;
  }

  const bool dropped = reset_reason == Http::StreamResetReason::Overflow;

  // A closing upstream connection resets every stream it carries, so count the lost connection
  // once rather than once per stream.
  const bool connection_termination_counted =
      reset_reason == Http::StreamResetReason::ConnectionTermination &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.outlier_detection_count_connection_termination_once") &&
      checkAndMarkConnectionTerminationCounted(upstream_request);
  if (connection_termination_counted) {
    ENVOY_STREAM_LOG(debug, "upstream connection termination already counted for outlier detection",
                     *callbacks_);
  }

  // Ignore upstream reset caused by a resource overflow.
  // Currently, circuit breakers can only produce this reset reason.
  // It means that this reason is cluster-wise, not upstream-related.
  // Therefore removing an upstream in the case of an overloaded cluster
  // would make the situation even worse.
  // https://github.com/envoyproxy/envoy/issues/25487
  if (!dropped && !connection_termination_counted) {
    // TODO: The reset may also come from upstream over the wire. In this case it should be
    // treated as external origin error and distinguished from local origin error.
    // This matters only when running OutlierDetection with split_external_local_origin_errors
    // config param set to true.
    updateOutlierDetection(Upstream::Outlier::Result::LocalOriginConnectFailed, upstream_request,
                           std::nullopt);
  }

  if (maybeRetryReset(reset_reason, upstream_request, TimeoutRetry::No)) {
    return;
  }

  const Http::Code error_code = (reset_reason == Http::StreamResetReason::ProtocolError)
                                    ? Http::Code::BadGateway
                                    : Http::Code::ServiceUnavailable;
  chargeUpstreamAbort(error_code, dropped, upstream_request);
  auto request_ptr = upstream_request.removeFromList(upstream_requests_);
  callbacks_->dispatcher().deferredDelete(std::move(request_ptr));

  // If there are other in-flight requests that might see an upstream response,
  // don't return anything downstream.
  if (numRequestsAwaitingHeaders() > 0 || pending_retries_ > 0) {
    return;
  }

  const StreamInfo::CoreResponseFlag response_flags = streamResetReasonToResponseFlag(reset_reason);

  const bool show_transport_failure =
      !transport_failure_reason.empty() &&
      !Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.hide_transport_failure_reason_in_response_body");
  const std::string body =
      absl::StrCat("upstream connect error or disconnect/reset before headers. ",
                   (is_retry_ ? "retried and the latest " : ""),
                   "reset reason: ", Http::Utility::resetReasonToString(reset_reason),
                   show_transport_failure ? ", transport failure reason: " : "",
                   show_transport_failure ? transport_failure_reason : "");
  const std::string& basic_details =
      downstream_response_started_ ? StreamInfo::ResponseCodeDetails::get().LateUpstreamReset
                                   : StreamInfo::ResponseCodeDetails::get().EarlyUpstreamReset;
  const std::string details = StringUtil::replaceAllEmptySpace(absl::StrCat(
      basic_details, "{", Http::Utility::resetReasonToString(reset_reason),
      transport_failure_reason.empty() ? "" : absl::StrCat("|", transport_failure_reason), "}"));
  onUpstreamAbort(error_code, response_flags, body, dropped, details);
}

void Filter::onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr host,
                                    bool pool_success) {
  if (!retry_complete_ && retry_state_ && host) {
    retry_state_->onHostAttempted(host);
  }

  if (!pool_success) {
    return;
  }

  // Track the attempted host in upstream info for access logging purposes.
  if (host && callbacks_->streamInfo().upstreamInfo()) {
    callbacks_->streamInfo().upstreamInfo()->addUpstreamHostAttempted(host);
  }

  if (request_vcluster_) {
    // The cluster increases its upstream_rq_total_ counter right before firing this onPoolReady
    // callback. Hence, the upstream request increases the virtual cluster's upstream_rq_total_ stat
    // here.
    request_vcluster_->stats().upstream_rq_total_.inc();
  }
  if (route_stats_context_.has_value()) {
    // The cluster increases its upstream_rq_total_ counter right before firing this onPoolReady
    // callback. Hence, the upstream request increases the route level upstream_rq_total_ stat
    // here.
    route_stats_context_->stats().upstream_rq_total_.inc();
  }
}

StreamInfo::CoreResponseFlag
Filter::streamResetReasonToResponseFlag(Http::StreamResetReason reset_reason) {
  switch (reset_reason) {
  case Http::StreamResetReason::LocalConnectionFailure:
  case Http::StreamResetReason::RemoteConnectionFailure:
  case Http::StreamResetReason::ConnectionTimeout:
    return StreamInfo::CoreResponseFlag::UpstreamConnectionFailure;
  case Http::StreamResetReason::ConnectionTermination:
    return StreamInfo::CoreResponseFlag::UpstreamConnectionTermination;
  case Http::StreamResetReason::LocalReset:
  case Http::StreamResetReason::LocalRefusedStreamReset:
  case Http::StreamResetReason::Http1PrematureUpstreamHalfClose:
    return StreamInfo::CoreResponseFlag::LocalReset;
  case Http::StreamResetReason::Overflow:
    return StreamInfo::CoreResponseFlag::UpstreamOverflow;
  case Http::StreamResetReason::RemoteReset:
  case Http::StreamResetReason::RemoteRefusedStreamReset:
  case Http::StreamResetReason::ConnectError:
    return StreamInfo::CoreResponseFlag::UpstreamRemoteReset;
  case Http::StreamResetReason::ProtocolError:
    return StreamInfo::CoreResponseFlag::UpstreamProtocolError;
  case Http::StreamResetReason::RemoteResetNoError:
    IS_ENVOY_BUG("unexpected RemoteResetNoError in streamResetReasonToResponseFlag");
    return StreamInfo::CoreResponseFlag::UpstreamRemoteReset;
  case Http::StreamResetReason::OverloadManager:
    return StreamInfo::CoreResponseFlag::OverloadManager;
  }

  PANIC_DUE_TO_CORRUPT_ENUM;
}

void Filter::handleNon5xxResponseHeaders(std::optional<Grpc::Status::GrpcStatus> grpc_status,
                                         UpstreamRequest& upstream_request, bool end_stream,
                                         uint64_t grpc_to_http_status) {
  // We need to defer gRPC success until after we have processed grpc-status in
  // the trailers.
  if (grpc_request_) {
    if (end_stream) {
      if (grpc_status && !Http::CodeUtility::is5xx(grpc_to_http_status)) {
        Upstream::HostUtility::chargeRequestSuccess(*upstream_request.upstreamHost());
      } else {
        Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
      }
    } else {
      upstream_request.grpcRqSuccessDeferred(true);
    }
  } else {
    Upstream::HostUtility::chargeRequestSuccess(*upstream_request.upstreamHost());
  }
}

void Filter::onUpstream1xxHeaders(Http::ResponseHeaderMapPtr&& headers,
                                  UpstreamRequest& upstream_request) {
  const uint64_t response_code = Http::Utility::getResponseStatus(*headers);
  chargeUpstreamCode(response_code, *headers, upstream_request.upstreamHost(), false);
  ENVOY_STREAM_LOG(debug, "upstream 1xx ({}).", *callbacks_, response_code);

  downstream_response_started_ = true;
  final_upstream_request_ = &upstream_request;
  resetOtherUpstreams(upstream_request);
  // Flush downstream high watermarks that were deferred before the response started, now that
  // downstream_response_started_ is set and competing hedges have been reset. Fanout may reset or
  // complete the stream synchronously via an upstream filter's watermark callback, so bail out
  // before forwarding headers if upstream_request was torn down.
  if (upstream_request.propagateWatermarksThroughFilterManager()) {
    upstream_request.maybeHandleDeferredReadDisable();
    if (upstream_request.cleanedUp()) {
      return;
    }
  }

  // Don't send retries after 100-Continue has been sent on. Arguably we could attempt to do a
  // retry, assume the next upstream would also send an 100-Continue and swallow the second one
  // but it's sketchy (as the subsequent upstream might not send a 100-Continue) and not worth
  // the complexity until someone asks for it.
  completeRetry();

  // Apply response_headers_to_remove to informational (1xx) responses so
  // upstream-internal headers are stripped before forwarding downstream.
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.response_headers_to_remove_on_1xx")) {
    for (const Http::LowerCaseString& header :
         route_entry_->responseHeaderTransforms(callbacks_->streamInfo(), false)
             .headers_to_remove) {
      headers->remove(header);
    }
  }

  callbacks_->encode1xxHeaders(std::move(headers));
}

void Filter::resetAll() {
  while (!upstream_requests_.empty()) {
    auto request_ptr = upstream_requests_.back()->removeFromList(upstream_requests_);
    request_ptr->resetStream();
    callbacks_->dispatcher().deferredDelete(std::move(request_ptr));
  }
}

void Filter::resetOtherUpstreams(UpstreamRequest& upstream_request) {
  // Pop each upstream request on the list and reset it if it's not the one
  // provided. At the end we'll move it back into the list.
  UpstreamRequestPtr final_upstream_request;
  while (!upstream_requests_.empty()) {
    UpstreamRequestPtr upstream_request_tmp =
        upstream_requests_.back()->removeFromList(upstream_requests_);
    if (upstream_request_tmp.get() != &upstream_request) {
      upstream_request_tmp->resetStream();
      // TODO: per-host stat for hedge abandoned.
      // TODO: cluster stat for hedge abandoned.
    } else {
      final_upstream_request = std::move(upstream_request_tmp);
    }
  }

  ASSERT(final_upstream_request);
  // Now put the final request back on this list.
  LinkedList::moveIntoList(std::move(final_upstream_request), upstream_requests_);
}

void Filter::onUpstreamHeaders(uint64_t response_code, Http::ResponseHeaderMapPtr&& headers,
                               UpstreamRequest& upstream_request, bool end_stream) {
  ENVOY_STREAM_LOG(debug, "upstream headers complete: end_stream={}", *callbacks_, end_stream);

  ASSERT(!host_selection_cancelable_);

  // Local replies generated by upstream HTTP filters did not come from the upstream host, so they
  // must not affect outlier detection, host health, ORCA load reports, host or upstream response
  // code stats, or upstream timing, and are not followed as internal redirects. They can still be
  // retried.
  const bool upstream_filter_local_reply = upstream_request.sentLocalReply();

  std::optional<Grpc::Status::GrpcStatus> grpc_status;
  uint64_t grpc_to_http_status = 0;
  if (!upstream_filter_local_reply) {
    // When grpc-status appears in response headers, convert grpc-status to HTTP status code
    // for outlier detection. This does not currently change any stats or logging and does not
    // handle the case when an error grpc-status is sent as a trailer.
    uint64_t response_code_for_outlier_detection = response_code;
    if (grpc_request_) {
      grpc_status = Grpc::Common::getGrpcStatus(*headers);
      if (grpc_status.has_value()) {
        grpc_to_http_status = Grpc::Utility::grpcToHttpStatus(grpc_status.value());
        response_code_for_outlier_detection = grpc_to_http_status;
      }
    } else {
      // Check cluster's http_protocol_options if different code should be reported to
      // outlier detector.
      std::optional<bool> matched = cluster_->processHttpForOutlierDetection(*headers);
      if (matched.has_value()) {
        // Outlier detector distinguishes only two values:
        // Anything >= 500 is error.
        // Anything < 500 is success.
        if (!matched.value()) {
          // Matcher returned non-match.
          // report success to outlier detector.
          response_code_for_outlier_detection = 200;
        } else {
          // Matcher returned match (treat the response as error).
          // If the original status code was error (>= 500), then report the
          // original status code to the outlier detector.
          if (response_code < 500) {
            response_code_for_outlier_detection = 500;
          }
        }
      }
    }

    maybeProcessOrcaLoadReport(*headers, upstream_request);

    // Check for degraded header
    const bool is_degraded = headers->EnvoyDegraded() != nullptr;

    // Ejection has priority over degradation: 5xx errors always trigger ejection logic.
    if (response_code_for_outlier_detection >= 500) {
      upstream_request.upstreamHost()->outlierDetector().putResult(
          Upstream::Outlier::Result::ExtOriginRequestFailed, response_code_for_outlier_detection);
    } else if (is_degraded) {
      // Only mark as degraded if response is successful (not 5xx).
      upstream_request.upstreamHost()->outlierDetector().putResult(
          Upstream::Outlier::Result::ExtOriginRequestDegraded, response_code_for_outlier_detection);
    } else {
      upstream_request.upstreamHost()->outlierDetector().putResult(
          Upstream::Outlier::Result::ExtOriginRequestSuccess, response_code_for_outlier_detection);
    }

    if (headers->EnvoyImmediateHealthCheckFail() != nullptr) {
      upstream_request.upstreamHost()->healthChecker().setUnhealthy(
          Upstream::HealthCheckHostMonitor::UnhealthyType::ImmediateHealthCheckFail);
    }
  }

  bool could_not_retry = false;

  // Check if this upstream request was already retried, for instance after
  // hitting a per try timeout. Don't retry it if we already have.
  if (!retry_complete_ && retry_state_ && canRetryWithBodyBufferingState()) {
    if (upstream_request.retried()) {
      // We already retried this request (presumably for a per try timeout) so
      // we definitely won't retry it again. Check if we would have retried it
      // if we could.
      bool retry_as_early_data; // Not going to be used as we are not retrying.
      could_not_retry = retry_state_->wouldRetryFromHeaders(*headers, *downstream_headers_,
                                                            retry_as_early_data) !=
                        RetryState::RetryDecision::NoRetry;
    } else {
      const RetryStatus retry_status = retry_state_->shouldRetryHeaders(
          *headers, *downstream_headers_,
          [this, can_use_http3 = upstream_request.upstreamStreamOptions().can_use_http3_,
           had_early_data = upstream_request.upstreamStreamOptions().can_send_early_data_](
              bool disable_early_data) -> void {
            doRetry((disable_early_data ? false : had_early_data), can_use_http3, TimeoutRetry::No);
          });
      updateStatsOnNoRetry(retry_status);

      if (retry_status == RetryStatus::Yes) {
        runRetryOptionsPredicates(upstream_request);
        pending_retries_++;
        if (!upstream_filter_local_reply) {
          Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
        }
        Http::CodeStats& code_stats = httpContext().codeStats();
        code_stats.chargeBasicResponseStat(cluster_->statsScope(), stats_.stat_names_.retry_,
                                           static_cast<Http::Code>(response_code),
                                           exclude_http_code_stats_);

        if (!end_stream || !upstream_request.encodeComplete()) {
          upstream_request.resetStream();
        }
        auto request_ptr = upstream_request.removeFromList(upstream_requests_);
        callbacks_->dispatcher().deferredDelete(std::move(request_ptr));
        return;
      } else if (retry_status == RetryStatus::NoOverflow) {
        callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow);
        could_not_retry = true;
      } else if (retry_status == RetryStatus::NoRetryLimitExceeded) {
        callbacks_->streamInfo().setResponseFlag(
            StreamInfo::CoreResponseFlag::UpstreamRetryLimitExceeded);
        could_not_retry = true;
      }
    }
  }

  // A local reply's Location header was not sent by the upstream host, so it is not followed as an
  // internal redirect.
  if (!upstream_filter_local_reply && route_entry_->internalRedirectPolicy().enabled() &&
      route_entry_->internalRedirectPolicy().shouldRedirectForResponseCode(
          static_cast<Http::Code>(response_code)) &&
      setupRedirect(*headers)) {
    return;
    // If the redirect could not be handled, fail open and let it pass to the
    // next downstream.
  }

  // Check if we got a "bad" response, but there are still upstream requests in
  // flight awaiting headers or scheduled retries. If so, exit to give them a
  // chance to return before returning a response downstream.
  if (could_not_retry && (numRequestsAwaitingHeaders() > 0 || pending_retries_ > 0)) {
    if (!upstream_filter_local_reply) {
      Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
    }

    // Reset the stream because there are other in-flight requests that we'll
    // wait around for and we're not interested in consuming any body/trailers.
    auto request_ptr = upstream_request.removeFromList(upstream_requests_);
    request_ptr->resetStream();
    callbacks_->dispatcher().deferredDelete(std::move(request_ptr));
    return;
  }

  // An HTTP upstream that forwards response headers through the upstream codec has answered the
  // request, so report LocalOriginRequestComplete here, past the retry checks. It resets both the
  // connection level and the request level failure counts, so pre-header timeouts don't pile up on
  // a host that keeps answering. Waiting for end_stream isn't enough: an upgraded stream never ends
  // with a normal completed response (an HTTP/1 one always ends in a reset), and a streaming
  // response the client cancels or the host resets never reaches it. A response that ends on these
  // headers is reported by onUpstreamComplete() instead. Require an HTTP upstream: a TCP or UDP
  // upstream that terminates the stream reports no protocol, and its response headers are Envoy's
  // own, so the host never answered.
  if (!end_stream && !upstream_filter_local_reply &&
      upstream_request.streamInfo().protocol().has_value() &&
      hostResponseStarted(upstream_request) &&
      ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.outlier_split_local_origin_request_failures")) {
    updateOutlierDetection(Upstream::Outlier::Result::LocalOriginRequestComplete, upstream_request,
                           std::nullopt);
  }

  // Only send upstream service time if we received the complete request and this is not a
  // premature response. A local reply from an upstream HTTP filter never reached the upstream.
  if (!upstream_filter_local_reply && DateUtil::timePointValid(downstream_request_complete_time_)) {
    Event::Dispatcher& dispatcher = callbacks_->dispatcher();
    MonotonicTime response_received_time = dispatcher.timeSource().monotonicTime();
    std::chrono::milliseconds ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        response_received_time - downstream_request_complete_time_);
    if (!config_->suppress_envoy_headers_) {
      headers->setEnvoyUpstreamServiceTime(ms.count());
    }
  }

  if (!upstream_filter_local_reply) {
    upstream_request.upstreamCanary(
        (headers->EnvoyUpstreamCanary() && headers->EnvoyUpstreamCanary()->value() == "true") ||
        upstream_request.upstreamHost()->canary());
    chargeUpstreamCode(response_code, *headers, upstream_request.upstreamHost(), false);
    if (!Http::CodeUtility::is5xx(response_code)) {
      handleNon5xxResponseHeaders(grpc_status, upstream_request, end_stream, grpc_to_http_status);
    }
  }

  // Append routing cookies
  for (const auto& header_value : downstream_set_cookies_) {
    headers->addReferenceKey(Http::Headers::get().SetCookie, header_value);
  }

  // Keep the response code details of an upstream HTTP filter local reply. Filters can also set
  // details on the upstream stream info for real upstream responses, so check sentLocalReply()
  // rather than whether details are set. The upstream request is only deferred-deleted, so its
  // details stay valid through encodeHeaders() below.
  absl::string_view details = StreamInfo::ResponseCodeDetails::get().ViaUpstream;
  if (upstream_filter_local_reply) {
    if (upstream_request.streamInfo().responseCodeDetails().has_value()) {
      details = *upstream_request.streamInfo().responseCodeDetails();
    }
    upstream_request.copyLocalReplyStreamInfoToDownstream(callbacks_->streamInfo());
  }
  callbacks_->streamInfo().setResponseCodeDetails(details);

  callbacks_->streamInfo().setResponseCode(response_code);
  downstream_response_started_ = true;
  final_upstream_request_ = &upstream_request;
  // Make sure that for request hedging, we end up with the correct final upstream info.
  callbacks_->streamInfo().setUpstreamInfo(final_upstream_request_->streamInfo().upstreamInfo());
  resetOtherUpstreams(upstream_request);
  // Flush deferred downstream high watermarks only after retry/redirect checks pass,
  // downstream_response_started_ is set, and losing hedges are reset, so discarded attempts never
  // pause upstream filters or charge paused-reading stats. Skipped on end_stream since no body
  // remains; bail out if a filter watermark callback synchronously tore down the request.
  if (upstream_request.propagateWatermarksThroughFilterManager() && !end_stream) {
    upstream_request.maybeHandleDeferredReadDisable();
    if (upstream_request.cleanedUp()) {
      return;
    }
  }

  // Cancel any pending retry timers before finalizing/modifying response headers so
  // onRetryComplete() always precedes onResponseHeaders() and StreamInfo updates are visible to
  // response formatters.
  completeRetry();

  // Modify response headers after we have set the final upstream info because we may need to
  // modify the headers based on the upstream host.
  //
  // Strip upstream hop-by-hop Keep-Alive header before applying user-configured response headers.
  // This ensures that Keep-Alive headers added via response_headers_to_add are preserved, since
  // HCM sanitization (mutateResponseHeaders) will skip removing Keep-Alive when this flag is on.
  // Only relevant for HTTP/1.x downstream connections.
  if (ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.preserve_downstream_keepalive")) {
    const auto protocol = callbacks_->streamInfo().protocol();
    if (protocol.has_value() && *protocol <= Http::Protocol::Http11) {
      headers->removeKeepAlive();
    }
  }
  const Formatter::Context formatter_context(downstream_headers_, headers.get(), {}, {}, {},
                                             &callbacks_->activeSpan());
  route_entry_->finalizeResponseHeaders(*headers, formatter_context, callbacks_->streamInfo());
  modify_headers_(*headers);

  if (end_stream) {
    onUpstreamComplete(upstream_request);
  }

  callbacks_->encodeHeaders(std::move(headers), end_stream, details);
}

void Filter::onUpstreamData(Buffer::Instance& data, UpstreamRequest& upstream_request,
                            bool end_stream) {
  // When route retry policy is configured and an upstream filter is returning StopIteration
  // in it's encodeHeaders() method, upstream_requests_.size() is equal to 0 in this case,
  // and we should just return.
  if (upstream_requests_.empty()) {
    return;
  }

  // Other than above case, this should be true because when we saw headers we
  // either reset the stream (hence wouldn't have made it to onUpstreamData) or
  // all other in-flight streams.
  ASSERT(upstream_requests_.size() == 1);
  if (end_stream) {
    // gRPC request termination without trailers is an error.
    if (upstream_request.grpcRqSuccessDeferred()) {
      Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
    }
    onUpstreamComplete(upstream_request);
  }

  callbacks_->encodeData(data, end_stream);
}

void Filter::onUpstreamTrailers(Http::ResponseTrailerMapPtr&& trailers,
                                UpstreamRequest& upstream_request) {
  // When route retry policy is configured and an upstream filter is returning StopIteration
  // in it's encodeHeaders() method, upstream_requests_.size() is equal to 0 in this case,
  // and we should just return.
  if (upstream_requests_.empty()) {
    return;
  }

  // Other than above case, this should be true because when we saw headers we
  // either reset the stream (hence wouldn't have made it to onUpstreamTrailers) or
  // all other in-flight streams.
  ASSERT(upstream_requests_.size() == 1);

  if (upstream_request.grpcRqSuccessDeferred()) {
    std::optional<Grpc::Status::GrpcStatus> grpc_status = Grpc::Common::getGrpcStatus(*trailers);
    if (grpc_status &&
        !Http::CodeUtility::is5xx(Grpc::Utility::grpcToHttpStatus(grpc_status.value()))) {
      Upstream::HostUtility::chargeRequestSuccess(*upstream_request.upstreamHost());
    } else {
      Upstream::HostUtility::chargeRequestError(*upstream_request.upstreamHost());
    }
  }

  if (!upstream_request.sentLocalReply()) {
    maybeProcessOrcaLoadReport(*trailers, upstream_request);
  }

  onUpstreamComplete(upstream_request);

  callbacks_->encodeTrailers(std::move(trailers));
}

void Filter::onUpstreamMetadata(Http::MetadataMapPtr&& metadata_map) {
  callbacks_->encodeMetadata(std::move(metadata_map));
}

void Filter::onUpstreamComplete(UpstreamRequest& upstream_request) {
  const bool upstream_filter_local_reply = upstream_request.sentLocalReply();
  // A local reply from an upstream HTTP filter never reached the host, so it says nothing about it.
  if (!upstream_filter_local_reply && hostResponseStarted(upstream_request) &&
      ENVOY_RUNTIME_FEATURE_ENABLED(
          "envoy.reloadable_features.outlier_split_local_origin_request_failures")) {
    // The response finished and came through the upstream codec, so request level local origin
    // failures are over.
    updateOutlierDetection(Upstream::Outlier::Result::LocalOriginRequestComplete, upstream_request,
                           std::nullopt);
  }
  if (!downstream_end_stream_) {
    // With upstream half-close enabled, keep sending the request if the upstream finished its
    // response first. An upstream HTTP filter local reply has already reset the upstream stream,
    // so there is nothing to keep sending to.
    if (upstream_half_close_enabled_ && !upstream_filter_local_reply) {
      return;
    }
    upstream_request.resetStream();
  }

  // A local reply from an upstream HTTP filter never reached the upstream host, so its timing is
  // not recorded in the timeout budget, outlier detection, or upstream response timing stats.
  if (upstream_filter_local_reply) {
    callbacks_->dispatcher().deferredDelete(upstream_request.removeFromList(upstream_requests_));
    cleanup();
    return;
  }

  Event::Dispatcher& dispatcher = callbacks_->dispatcher();
  std::chrono::milliseconds response_time = std::chrono::duration_cast<std::chrono::milliseconds>(
      dispatcher.timeSource().monotonicTime() - downstream_request_complete_time_);

  Upstream::ClusterTimeoutBudgetStatsOptRef tb_stats = cluster()->timeoutBudgetStats();
  if (tb_stats.has_value()) {
    tb_stats->upstream_rq_timeout_budget_percent_used_.recordValue(
        FilterUtility::percentageOfTimeout(response_time, timeout_.global_timeout_));
  }

  if (config_->emit_dynamic_stats_ && !callbacks_->streamInfo().healthCheck() &&
      DateUtil::timePointValid(downstream_request_complete_time_)) {
    upstream_request.upstreamHost()->outlierDetector().putResponseTime(response_time);
    const bool internal_request = Http::HeaderUtility::isEnvoyInternalRequest(*downstream_headers_);

    Http::CodeStats& code_stats = httpContext().codeStats();
    Http::CodeStats::ResponseTimingInfo info{
        config_->scope_,
        cluster_->statsScope(),
        config_->empty_stat_name_,
        response_time,
        upstream_request.upstreamCanary(),
        internal_request,
        route_->virtualHost().statName(),
        request_vcluster_ ? request_vcluster_->statName() : config_->empty_stat_name_,
        route_stats_context_.has_value() ? route_stats_context_->statName()
                                         : config_->empty_stat_name_,
        config_->zone_name_,
        upstreamZone(upstream_request.upstreamHost())};

    code_stats.chargeResponseTiming(info);

    if (alt_stat_prefix_ != nullptr) {
      Http::CodeStats::ResponseTimingInfo info{config_->scope_,
                                               cluster_->statsScope(),
                                               alt_stat_prefix_->statName(),
                                               response_time,
                                               upstream_request.upstreamCanary(),
                                               internal_request,
                                               config_->empty_stat_name_,
                                               config_->empty_stat_name_,
                                               config_->empty_stat_name_,
                                               config_->zone_name_,
                                               upstreamZone(upstream_request.upstreamHost())};

      code_stats.chargeResponseTiming(info);
    }
  }

  // Defer deletion as this is generally called under the stack of the upstream
  // request, and immediate deletion is dangerous.
  callbacks_->dispatcher().deferredDelete(upstream_request.removeFromList(upstream_requests_));
  cleanup();
}

bool Filter::setupRedirect(const Http::ResponseHeaderMap& headers) {
  ENVOY_STREAM_LOG(debug, "attempting internal redirect", *callbacks_);
  const Http::HeaderEntry* location = headers.Location();

  const uint64_t status_code = Http::Utility::getResponseStatus(headers);

  // Redirects are not supported for streaming requests yet.
  if (downstream_end_stream_ && (!request_buffer_overflowed_) &&
      (!skipped_request_body_buffering_) && location != nullptr &&
      convertRequestHeadersForInternalRedirect(*downstream_headers_, headers, *location,
                                               status_code) &&
      callbacks_->recreateStream(&headers)) {
    ENVOY_STREAM_LOG(debug, "Internal redirect succeeded", *callbacks_);
    cluster_->trafficStats()->upstream_internal_redirect_succeeded_total_.inc();
    return true;
  }
  // convertRequestHeadersForInternalRedirect logs failure reasons but log
  // details for other failure modes here.
  if (!downstream_end_stream_) {
    ENVOY_STREAM_LOG(debug, "Internal redirect failed: request incomplete", *callbacks_);
  } else if (request_buffer_overflowed_) {
    ENVOY_STREAM_LOG(debug, "Internal redirect failed: request body overflow", *callbacks_);
  } else if (skipped_request_body_buffering_) {
    ENVOY_STREAM_LOG(debug, "Internal redirect failed: request body buffering disabled",
                     *callbacks_);
  } else if (location == nullptr) {
    ENVOY_STREAM_LOG(debug, "Internal redirect failed: missing location header", *callbacks_);
  }

  cluster_->trafficStats()->upstream_internal_redirect_failed_total_.inc();
  return false;
}

bool Filter::convertRequestHeadersForInternalRedirect(
    Http::RequestHeaderMap& downstream_headers, const Http::ResponseHeaderMap& upstream_headers,
    const Http::HeaderEntry& internal_redirect, uint64_t status_code) {
  if (!downstream_headers.Path()) {
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: no path in downstream_headers", *callbacks_);
    return false;
  }

  absl::string_view redirect_url = internal_redirect.value().getStringView();
  // Make sure the redirect response contains a URL to redirect to.
  if (redirect_url.empty()) {
    stats_.passthrough_internal_redirect_bad_location_.inc();
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: empty location", *callbacks_);
    return false;
  }
  Http::Utility::Url absolute_url;
  if (!absolute_url.initialize(redirect_url, false)) {
    stats_.passthrough_internal_redirect_bad_location_.inc();
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: invalid location {}", *callbacks_,
                     redirect_url);
    return false;
  }

  const auto& policy = route_entry_->internalRedirectPolicy();
  // Don't change the scheme from the original request
  const bool scheme_is_http = schemeIsHttp(downstream_headers, callbacks_->connection());
  const bool target_is_http = Http::Utility::schemeIsHttp(absolute_url.scheme());
  if (!policy.isCrossSchemeRedirectAllowed() && scheme_is_http != target_is_http) {
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: incorrect scheme for {}", *callbacks_,
                     redirect_url);
    stats_.passthrough_internal_redirect_unsafe_scheme_.inc();
    return false;
  }

  const StreamInfo::FilterStateSharedPtr& filter_state = callbacks_->streamInfo().filterState();
  // Make sure that performing the redirect won't result in exceeding the configured number of
  // redirects allowed for this route.
  StreamInfo::UInt32Accessor* num_internal_redirect{};

  if (num_internal_redirect = filter_state->getDataMutable<StreamInfo::UInt32Accessor>(
          NumInternalRedirectsFilterStateName);
      num_internal_redirect == nullptr) {
    auto state = std::make_shared<StreamInfo::UInt32AccessorImpl>(0);
    num_internal_redirect = state.get();

    filter_state->setData(NumInternalRedirectsFilterStateName, std::move(state),
                          StreamInfo::FilterState::LifeSpan::Request);
  }

  if (num_internal_redirect->value() >= policy.maxInternalRedirects()) {
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: redirect limits exceeded.", *callbacks_);
    stats_.passthrough_internal_redirect_too_many_redirects_.inc();
    return false;
  }
  // Copy the old values, so they can be restored if the redirect fails.
  const bool scheme_is_set = (downstream_headers.Scheme() != nullptr);

  std::unique_ptr<Http::RequestHeaderMapImpl> saved_headers = Http::RequestHeaderMapImpl::create();
  Http::RequestHeaderMapImpl::copyFrom(*saved_headers, downstream_headers);

  for (const Http::LowerCaseString& header :
       route_entry_->internalRedirectPolicy().responseHeadersToCopy()) {
    Http::HeaderMap::GetResult result = upstream_headers.get(header);
    Http::HeaderMap::GetResult downstream_result = downstream_headers.get(header);
    if (result.empty()) {
      // Clear headers if present, else do nothing:
      if (downstream_result.empty()) {
        continue;
      }
      downstream_headers.remove(header);
    } else {
      // The header exists in the response, copy into the downstream headers
      if (!downstream_result.empty()) {
        downstream_headers.remove(header);
      }
      for (size_t idx = 0; idx < result.size(); idx++) {
        downstream_headers.addCopy(header, result[idx]->value().getStringView());
      }
    }
  }

  Cleanup restore_original_headers(
      [&downstream_headers, scheme_is_set, scheme_is_http, &saved_headers]() {
        downstream_headers.clear();
        if (scheme_is_set) {
          downstream_headers.setScheme(scheme_is_http ? Http::Headers::get().SchemeValues.Http
                                                      : Http::Headers::get().SchemeValues.Https);
        }

        Http::RequestHeaderMapImpl::copyFrom(downstream_headers, *saved_headers);
      });

  // Replace the original host, scheme and path.
  downstream_headers.setScheme(absolute_url.scheme());
  downstream_headers.setHost(absolute_url.hostAndPort());

  auto path_and_query = absolute_url.pathAndQueryParams();
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http_reject_path_with_fragment")) {
    // Envoy treats internal redirect as a new request and will reject it if URI path
    // contains #fragment. However the Location header is allowed to have #fragment in URI path. To
    // prevent Envoy from rejecting internal redirect, strip the #fragment from Location URI if it
    // is present.
    auto fragment_pos = path_and_query.find('#');
    path_and_query = path_and_query.substr(0, fragment_pos);
  }
  downstream_headers.setPath(path_and_query);

  // Only clear the route cache if there are downstream callbacks. There aren't, for example,
  // for async connections.
  if (callbacks_->downstreamCallbacks()) {
    callbacks_->downstreamCallbacks()->clearRouteCache();
  }
  const auto route = callbacks_->route();
  // Don't allow a redirect to a non existing route.
  if (!route) {
    stats_.passthrough_internal_redirect_no_route_.inc();
    ENVOY_STREAM_LOG(trace, "Internal redirect failed: no route found", *callbacks_);
    return false;
  }

  const auto& route_name = route->routeName();
  for (const auto& predicate : policy.predicates()) {
    if (!predicate->acceptTargetRoute(*filter_state, route_name, !scheme_is_http,
                                      !target_is_http)) {
      stats_.passthrough_internal_redirect_predicate_.inc();
      ENVOY_STREAM_LOG(trace,
                       "Internal redirect failed: rejecting redirect targeting {}, by {} predicate",
                       *callbacks_, route_name, predicate->name());
      return false;
    }
  }

  // See https://tools.ietf.org/html/rfc7231#section-6.4.4.
  if (status_code == enumToInt(Http::Code::SeeOther) &&
      downstream_headers.getMethodValue() != Http::Headers::get().MethodValues.Get &&
      downstream_headers.getMethodValue() != Http::Headers::get().MethodValues.Head) {
    downstream_headers.setMethod(Http::Headers::get().MethodValues.Get);
    downstream_headers.remove(Http::Headers::get().ContentLength);
    // Requests without any body never allocate a decoding buffer, so we only drain when one exists.
    // For example, a POST request with end_stream on headers will not allocate a decoding buffer.
    if (callbacks_->decodingBuffer()) {
      callbacks_->modifyDecodingBuffer([](Buffer::Instance& data) { data.drain(data.length()); });
    }
  }

  num_internal_redirect->increment();
  restore_original_headers.cancel();
  // Preserve the original request URL for the second pass.
  downstream_headers.setEnvoyOriginalUrl(
      absl::StrCat(scheme_is_http ? Http::Headers::get().SchemeValues.Http
                                  : Http::Headers::get().SchemeValues.Https,
                   "://", saved_headers->getHostValue(), saved_headers->getPathValue()));
  return true;
}

void Filter::runRetryOptionsPredicates(UpstreamRequest& retriable_request) {
  for (const auto& options_predicate : getEffectiveRetryPolicy()->retryOptionsPredicates()) {
    const Upstream::RetryOptionsPredicate::UpdateOptionsParameters parameters{
        retriable_request.streamInfo(), upstreamSocketOptions()};
    auto ret = options_predicate->updateOptions(parameters);
    if (ret.new_upstream_socket_options_.has_value()) {
      upstream_options_ = ret.new_upstream_socket_options_.value();
    }
  }
}

void Filter::completeRetry() {
  if (!retry_complete_) {
    retry_complete_ = true;
    if (retry_state_ != nullptr) {
      retry_state_->onRetryComplete(callbacks_->streamInfo());
    }
  }
}

void Filter::clearRouterAutoSniAndSan() {
  auto& filter_state = callbacks_->streamInfo().filterState();
  if (auto_sni_applied_) {
    filter_state->clearIndexedData(StreamInfo::FilterStateIndex::UpstreamServerName,
                                   StreamInfo::FilterState::LifeSpan::FilterChain);
    auto_sni_applied_ = false;
  }
  if (auto_san_applied_) {
    filter_state->clearIndexedData(StreamInfo::FilterStateIndex::UpstreamSubjectAltNames,
                                   StreamInfo::FilterState::LifeSpan::FilterChain);
    auto_san_applied_ = false;
  }
}

void Filter::updateUpstreamTransportSocketOptions(const Http::RequestHeaderMap& headers) {
  const auto& upstream_http_protocol_options =
      cluster_->httpProtocolOptions().upstreamHttpProtocolOptions();
  if (upstream_http_protocol_options && (upstream_http_protocol_options->auto_sni() ||
                                         upstream_http_protocol_options->auto_san_validation())) {
    // Default the header to Host/Authority header.
    absl::string_view header_value = headers.getHostValue();

    // Check whether `override_auto_sni_header` is specified.
    if (const auto& override_header = upstream_http_protocol_options->override_auto_sni_header();
        !override_header.empty()) {
      // Use the header value from `override_auto_sni_header` to set the SNI value.
      const auto override_header_value = headers.get(Http::LowerCaseString(override_header));
      if (override_header_value.size() > 1) {
        ENVOY_STREAM_LOG(info, "Multiple values for auto sni header '{}' and use the first one",
                         *callbacks_, override_header);
      }
      if (!override_header_value.empty() && !override_header_value[0]->value().empty()) {
        header_value = override_header_value[0]->value().getStringView();
      }
    }

    auto& filter_state = callbacks_->streamInfo().filterState();

    // Parse the authority header value to extract the host and check if it's an IP address.
    const auto parsed_authority = Http::Utility::parseAuthority(header_value);

    if (!parsed_authority.is_ip_address_ && upstream_http_protocol_options->auto_sni() &&
        !filter_state->hasIndexedData(StreamInfo::FilterStateIndex::UpstreamServerName)) {
      filter_state->setIndexedData<StreamInfo::FilterStateIndex::UpstreamServerName>(
          std::make_shared<Network::UpstreamServerName>(parsed_authority.host_),
          StreamInfo::FilterState::LifeSpan::FilterChain);
      auto_sni_applied_ = true;
    }

    if (upstream_http_protocol_options->auto_san_validation() &&
        !filter_state->hasIndexedData(StreamInfo::FilterStateIndex::UpstreamSubjectAltNames)) {
      filter_state->setIndexedData<StreamInfo::FilterStateIndex::UpstreamSubjectAltNames>(
          std::make_shared<Network::UpstreamSubjectAltNames>(
              std::vector<std::string>{std::string(parsed_authority.host_)}),
          StreamInfo::FilterState::LifeSpan::FilterChain);
      auto_san_applied_ = true;
    }
  }

  transport_socket_options_ = Network::TransportSocketOptionsUtility::fromFilterState(
      *callbacks_->streamInfo().filterState());
}

void Filter::doRetry(bool can_send_early_data, bool can_use_http3, TimeoutRetry is_timeout_retry) {
  if (retry_complete_) {
    IS_ENVOY_BUG("doRetry called after retry completion");
    return;
  }
  ENVOY_STREAM_LOG(debug, "performing retry", *callbacks_);

  is_retry_ = true;
  attempt_count_++;
  callbacks_->streamInfo().setAttemptCount(attempt_count_);
  ASSERT(pending_retries_ > 0);
  pending_retries_--;
  if (host_selection_cancelable_) {
    // If there was a timeout during host selection, cancel this selection
    // attempt before potentially creating a new one.
    host_selection_cancelable_->cancel();
    host_selection_cancelable_.reset();
  }

  // Refresh LB metadata_match_, router-applied auto-SNI/SAN + transport_socket_options_, and
  // upstream :scheme when onRetryAttempt updates headers, FilterState, or DynamicMetadata across
  // attempts. Note that the cached route is not refreshed on retry; cluster refresh is gated
  // separately by cross_cluster_retry_ below.
  //
  // On non-hedged retries, clear router-applied auto-SNI/SAN before onRetryAttempt() so Attempt 1
  // transport-socket values do not leak into Attempt 2. Pre-router downstream overrides leave
  // auto_sni_applied_/auto_san_applied_ false and are kept, and overrides set in onRetryAttempt()
  // run after this call and are also kept. Skip mutating auto-SNI/SAN and
  // transport_socket_options_ when hedge_on_per_try_timeout_ is enabled because earlier attempts
  // remain in flight and share downstream FilterState and transport_socket_options_.
  if (refresh_transport_and_lb_on_retry_ && !hedging_params_.hedge_on_per_try_timeout_) {
    clearRouterAutoSniAndSan();
  }

  if (retry_state_) {
    retry_state_->onRetryAttempt(*downstream_headers_, callbacks_->streamInfo());
  }

  if (cross_cluster_retry_) {
    // If the cross cluster retry is enabled, we need to refresh the route cluster for this attempt.
    //
    // TODO(wbpcode): In current implementation, although we will refresh the target upstream
    // cluster for this retry attempt. But part of initial cluster's configuration like circuit
    // breaking, retry policy and so on will still be used for this request because it will bring
    // lots of complexity to refresh all these state and bring limited benefit.
    callbacks_->downstreamCallbacks()->refreshRouteCluster();
  }

  // Clusters can technically get removed by CDS during a retry. Make sure it still exists.
  const auto cluster = config_->cm_.getThreadLocalCluster(route_entry_->clusterName());
  std::unique_ptr<GenericConnPool> generic_conn_pool;
  if (cluster == nullptr) {
    sendNoHealthyUpstreamResponse({});
    cleanup();
    return;
  }

  if (auto cluster_info = cluster->info(); cluster_info != cluster_) {
    ENVOY_STREAM_LOG(debug, "cross cluster retry from {} to {}", *callbacks_, cluster_->name(),
                     cluster_info->name());
    expired_clusters_.emplace_back(std::move(cluster_));
    cluster_ = std::move(cluster_info);
  }

  if (refresh_transport_and_lb_on_retry_) {
    metadata_match_.reset();
    if (!hedging_params_.hedge_on_per_try_timeout_) {
      updateUpstreamTransportSocketOptions(*downstream_headers_);
    }
  }

  // Update retry stats for the retry attempt before doing host selection, so that the stats are
  // updated even if host selection fails or is slow. This also ensures that if the retry attempt
  // fails due to a timeout during host selection, the retry attempt will be counted in the retry
  // stats.
  const RetryState::DoRetryType do_retry_type =
      retry_state_ ? retry_state_->doRetryType() : RetryState::DoRetryType::Immediately;
  updateStatsOnDoRetry(do_retry_type);

  callbacks_->streamInfo().downstreamTiming().setValue(
      "envoy.router.host_selection_start_ms",
      callbacks_->dispatcher().timeSource().monotonicTime());
  auto host_selection_response = cluster->chooseHost(this);
  if (!host_selection_response.cancelable ||
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.async_host_selection")) {
    if (host_selection_response.cancelable) {
      host_selection_response.cancelable->cancel();
    }

    GenericConnPoolPtr generic_conn_pool = createConnPoolOrHandleFailure(
        std::move(host_selection_response.host), cluster, host_selection_response.details,
        host_selection_response.failure_status);
    if (generic_conn_pool != nullptr) {
      // This branch handles the common case of synchronous host selection, as
      // well as handling unsupported asynchronous host selection (by treating it
      // as host selection failure).
      continueDoRetry(can_send_early_data, can_use_http3, is_timeout_retry,
                      std::move(generic_conn_pool));
    }
    return;
  }

  ENVOY_STREAM_LOG(debug, "Handling asynchronous host selection for retry\n", *callbacks_);
  // Again latch the cancel handle, and set up the callback to be called when host
  // selection is complete.
  host_selection_cancelable_ = std::move(host_selection_response.cancelable);
  on_host_selected_ = ([this, can_send_early_data, can_use_http3,
                        is_timeout_retry](GenericConnPoolPtr generic_conn_pool) -> void {
    continueDoRetry(can_send_early_data, can_use_http3, is_timeout_retry,
                    std::move(generic_conn_pool));
  });
}

void Filter::continueDoRetry(bool can_send_early_data, bool can_use_http3,
                             TimeoutRetry is_timeout_retry, GenericConnPoolPtr generic_conn_pool) {
  ASSERT(generic_conn_pool != nullptr);
  if (refresh_transport_and_lb_on_retry_) {
    FilterUtility::setUpstreamScheme(
        *downstream_headers_,
        callbacks_->streamInfo().downstreamAddressProvider().sslConnection() != nullptr,
        generic_conn_pool->host()->transportSocketFactory().sslCtx() != nullptr,
        callbacks_->streamInfo().shouldSchemeMatchUpstream());
  }
  maybeEnableUpstreamHalfClose(*generic_conn_pool);
  UpstreamRequestPtr upstream_request = std::make_unique<UpstreamRequest>(
      *this, std::move(generic_conn_pool), can_send_early_data, can_use_http3,
      static_cast<bool>(upstream_half_close_enabled_) /*enable_half_close*/);

  if (include_attempt_count_in_request_) {
    downstream_headers_->setEnvoyAttemptCount(attempt_count_);
  }

  if (include_timeout_retry_header_in_request_) {
    downstream_headers_->setEnvoyIsTimeoutRetry(is_timeout_retry == TimeoutRetry::Yes ? "true"
                                                                                      : "false");
  }

  // The request timeouts only account for time elapsed since the downstream request completed
  // which might not have happened yet, in which case zero time has elapsed.
  std::chrono::milliseconds elapsed_time = std::chrono::milliseconds::zero();

  if (DateUtil::timePointValid(downstream_request_complete_time_)) {
    Event::Dispatcher& dispatcher = callbacks_->dispatcher();
    elapsed_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        dispatcher.timeSource().monotonicTime() - downstream_request_complete_time_);
  }

  FilterUtility::setTimeoutHeaders(elapsed_time.count(), timeout_, *route_entry_,
                                   *downstream_headers_, !config_->suppress_envoy_headers_,
                                   grpc_request_, hedging_params_.hedge_on_per_try_timeout_);

  const bool replay_decoding_buffer =
      !callbacks_->streamInfo().shouldDisableRequestBodyBuffering() &&
      callbacks_->decodingBuffer() != nullptr;
  UpstreamRequest* upstream_request_tmp = upstream_request.get();
  LinkedList::moveIntoList(std::move(upstream_request), upstream_requests_);
  upstream_requests_.front()->acceptHeadersFromRouter(
      !replay_decoding_buffer && !downstream_trailers_ && downstream_end_stream_);
  // It's possible we got immediately reset which means the upstream request we just
  // added to the front of the list might have been removed, so we need to check to make
  // sure we don't send data on the wrong request.
  if (!upstream_requests_.empty() && (upstream_requests_.front().get() == upstream_request_tmp)) {
    if (replay_decoding_buffer) {
      // If we are doing a retry we need to make a copy.
      Buffer::OwnedImpl copy(*callbacks_->decodingBuffer());
      upstream_requests_.front()->acceptDataFromRouter(copy, !downstream_trailers_ &&
                                                                 downstream_end_stream_);
    }

    if (!upstream_requests_.empty() && (upstream_requests_.front().get() == upstream_request_tmp) &&
        downstream_trailers_) {
      upstream_requests_.front()->acceptTrailersFromRouter(*downstream_trailers_);
    }
  }
}

uint32_t Filter::numRequestsAwaitingHeaders() {
  return std::count_if(upstream_requests_.begin(), upstream_requests_.end(),
                       [](const auto& req) -> bool { return req->awaitingHeaders(); });
}

bool Filter::checkDropOverload(Upstream::ThreadLocalCluster& cluster) {
  if (cluster.dropOverload().value()) {
    ENVOY_STREAM_LOG(debug, "Router filter: cluster DROP_OVERLOAD configuration: {}", *callbacks_,
                     cluster.dropOverload().value());

    if (cluster.dropOverload().value() == 1.0) {
      ENVOY_STREAM_LOG(
          debug, "The configured DROP_OVERLOAD ratio is 100%, drop everything unconditionally.",
          *callbacks_);
      callbacks_->streamInfo().setResponseFlag(
          StreamInfo::CoreResponseFlag::UnconditionalDropOverload);
      chargeUpstreamCode(Http::Code::ServiceUnavailable, {}, true);
      callbacks_->sendLocalReply(
          Http::Code::ServiceUnavailable, "unconditional drop overload",
          [this](Http::ResponseHeaderMap& headers) {
            if (!config_->suppress_envoy_headers_) {
              headers.addReference(Http::Headers::get().EnvoyUnconditionalDropOverload,
                                   Http::Headers::get().EnvoyUnconditionalDropOverloadValues.True);
            }
            modify_headers_(headers);
          },
          std::nullopt, StreamInfo::ResponseCodeDetails::get().UnconditionalDropOverload);

      cluster.info()->loadReportStats().upstream_rq_drop_overload_.inc();
      return true;
    }

    if (config_->random_.bernoulli(cluster.dropOverload())) {
      ENVOY_STREAM_LOG(debug, "The request is dropped by DROP_OVERLOAD", *callbacks_);
      callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::DropOverLoad);
      chargeUpstreamCode(Http::Code::ServiceUnavailable, {}, true);
      callbacks_->sendLocalReply(
          Http::Code::ServiceUnavailable, "drop overload",
          [this](Http::ResponseHeaderMap& headers) {
            if (!config_->suppress_envoy_headers_) {
              headers.addReference(Http::Headers::get().EnvoyDropOverload,
                                   Http::Headers::get().EnvoyDropOverloadValues.True);
            }
            modify_headers_(headers);
          },
          std::nullopt, StreamInfo::ResponseCodeDetails::get().DropOverload);

      cluster.info()->loadReportStats().upstream_rq_drop_overload_.inc();
      return true;
    }
  }
  return false;
}

void Filter::maybeProcessOrcaLoadReport(const Envoy::Http::HeaderMap& headers_or_trailers,
                                        UpstreamRequest& upstream_request) {
  // Process the load report only once, so if response has report in headers,
  // then don't process it in trailers.
  if (orca_load_report_received_) {
    return;
  }
  // Check whether we need to send the load report to the LRS or invoke the ORCA
  // callbacks.
  Upstream::HostDescriptionOptConstRef upstream_host = upstream_request.upstreamHost();

  // The upstream host should always be available because the upstream request has got
  // the response headers/trailers from the upstream host.
  ASSERT(upstream_host.has_value(), "upstream host is not available for upstream request");

  // Inline capacity of 2 covers the typical case of 1-2 LB policies per host.
  absl::InlinedVector<Upstream::HostLbPolicyData*, 2> orca_recipients;
  Upstream::HostUtility::forEachOrcaLoadReportRecipient(
      *upstream_host, [&](Upstream::HostLbPolicyData& data) { orca_recipients.push_back(&data); });

  if (!cluster_->lrsReportMetricNames().has_value() && orca_recipients.empty()) {
    // If the cluster doesn't have LRS metric names configured then there is no need to
    // extract the stats for LRS.
    // If the host doesn't have any LB policy data interested in ORCA reports then
    // the LB policy doesn't care about the ORCA load report.
    // Return early here to avoid parsing the ORCA load report because no one is interested
    // in it.
    return;
  }

  absl::StatusOr<xds::data::orca::v3::OrcaLoadReport> orca_load_report =
      Envoy::Orca::parseOrcaLoadReportHeaders(headers_or_trailers);
  if (!orca_load_report.ok()) {
    ENVOY_STREAM_LOG(trace, "Headers don't have orca load report: {}", *callbacks_,
                     orca_load_report.status().message());
    return;
  }

  orca_load_report_received_ = true;

  if (cluster_->lrsReportMetricNames().has_value()) {
    ENVOY_STREAM_LOG(trace, "Adding ORCA load report {} to load metrics", *callbacks_,
                     orca_load_report->DebugString());
    Envoy::Orca::addOrcaLoadReportToLoadMetricStats(
        *cluster_->lrsReportMetricNames(), *orca_load_report, upstream_host->loadMetricStats());
  }
  if (!orca_recipients.empty()) {
    ENVOY_STREAM_LOG(trace, "orca_load_report for {} report = {}", *callbacks_,
                     upstream_host->address()->asString(), orca_load_report->DebugString());
    for (auto* data : orca_recipients) {
      const absl::Status status =
          data->onOrcaLoadReport(*orca_load_report, callbacks_->streamInfo());
      if (!status.ok()) {
        ENVOY_LOG_PERIODIC(error, std::chrono::seconds(10),
                           "LB policy onOrcaLoadReport failed: {} for load report {}",
                           status.message(), orca_load_report->DebugString());
      }
    }
  }
}

const Router::RetryPolicy* Filter::getEffectiveRetryPolicy() const {
  // Use the initial cluster's retry policy if available, even after a cross-cluster retry
  // moves the initial cluster into expired_clusters_. The most specific policy wins;
  // if no cluster-level policy is configured, fall back to route-level policy.
  const auto& initial_cluster = !expired_clusters_.empty() ? expired_clusters_.front() : cluster_;
  const Router::RetryPolicy* retry_policy =
      initial_cluster != nullptr ? initial_cluster->httpProtocolOptions().retryPolicy() : nullptr;
  if (retry_policy == nullptr) {
    retry_policy = route_entry_->retryPolicy().get();
  }
  return retry_policy;
}

#define INC_RETRY_STATS(STAT)                                                                      \
  cluster_->trafficStats()->STAT.inc();                                                            \
  if (request_vcluster_) {                                                                         \
    request_vcluster_->stats().STAT.inc();                                                         \
  }                                                                                                \
  if (route_stats_context_) {                                                                      \
    route_stats_context_->stats().STAT.inc();                                                      \
  }

// Updates retry-related stats across cluster, virtual-cluster, and route scopes based on the
// outcome of a shouldRetry* call.
void Filter::updateStatsOnNoRetry(RetryStatus retry_status) {
  switch (retry_status) {
  case RetryStatus::No:
    // If this request is itself a retry and the response no longer needs
    // another retry, the retry was successful.
    if (is_retry_) {
      INC_RETRY_STATS(upstream_rq_retry_success_);
    }
    break;
  case RetryStatus::NoRetryLimitExceeded:
    INC_RETRY_STATS(upstream_rq_retry_limit_exceeded_);
    break;
  case RetryStatus::NoOverflow:
    INC_RETRY_STATS(upstream_rq_retry_overflow_);
    break;
  case RetryStatus::Yes:
    // This case should be handled in the doRetry() call specifically.
    break;
  case RetryStatus::NoRuntime:
    // No stats to update for this case.
    break;
  }
}

void Filter::updateStatsOnDoRetry(RetryState::DoRetryType do_retry_type) {
  INC_RETRY_STATS(upstream_rq_retry_);

  switch (do_retry_type) {
  case RetryState::DoRetryType::Immediately:
    // No backoff applied, so no additional stats to update.
    break;
  case RetryState::DoRetryType::Ratelimited:
    cluster_->trafficStats()->upstream_rq_retry_backoff_ratelimited_.inc();
    break;
  case RetryState::DoRetryType::Exponential:
    cluster_->trafficStats()->upstream_rq_retry_backoff_exponential_.inc();
    break;
  }
}

RetryStatePtr ProdFilter::createRetryState(const RetryPolicy& policy,
                                           Http::RequestHeaderMap& request_headers,
                                           const Upstream::ClusterInfo& cluster,
                                           Server::Configuration::CommonFactoryContext& context,
                                           Event::Dispatcher& dispatcher,
                                           Upstream::ResourcePriority priority) {
  RetryStatePtr retry_state = policy.createRetryState(
      request_headers, cluster, context, dispatcher, priority,
      makeOptRefFromPtr(callbacks() ? &callbacks()->streamInfo() : nullptr));
  if (retry_state != nullptr && retry_state->isAutomaticallyConfiguredForHttp3()) {
    // Since doing retry will make Envoy to buffer the request body, if upstream using HTTP/3 is the
    // only reason for doing retry, set the buffer limit to 0 so that we don't retry or
    // buffer safe requests with body which is not common.
    setRequestBodyBufferLimit(0);
  }
  return retry_state;
}

} // namespace Router
} // namespace Envoy
