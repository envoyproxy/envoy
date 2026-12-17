#include "source/common/router/upstream_request.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/grpc/status.h"
#include "envoy/http/conn_pool.h"
#include "envoy/http/header_map.h"
#include "envoy/http/protocol.h"
#include "envoy/runtime/runtime.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/tracing/trace_reason.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/assert.h"
#include "source/common/common/dump_state_utils.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/common/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"
#include "source/common/network/application_protocol.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/network/upstream_subject_alt_names.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/debug_config.h"
#include "source/common/router/router.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/router/upstream_filter_state.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/stream_info/stream_id_provider_impl.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/extensions/common/proxy_protocol/proxy_protocol_header.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

namespace {

bool isInternalListenerAddress(const Network::Address::InstanceConstSharedPtr& address) {
  return address != nullptr && address->type() == Network::Address::Type::EnvoyInternal;
}

} // namespace

// The upstream HTTP filter manager class.
class UpstreamFilterManager : public Http::FilterManager {
public:
  UpstreamFilterManager(Http::FilterManagerCallbacks& filter_manager_callbacks,
                        Event::Dispatcher& dispatcher, OptRef<const Network::Connection> connection,
                        uint64_t stream_id, Buffer::BufferMemoryAccountSharedPtr account,
                        bool proxy_100_continue, uint32_t buffer_limit, UpstreamRequest& request)
      : FilterManager(filter_manager_callbacks, dispatcher, connection, stream_id, account,
                      proxy_100_continue, buffer_limit),
        upstream_request_(request) {}

  StreamInfo::StreamInfo& streamInfo() override {
    if (upstream_request_.upstream_filter_state_ != nullptr) {
      return upstream_request_.streamInfo();
    }
    return upstream_request_.parent_.callbacks()->streamInfo();
  }
  const StreamInfo::StreamInfo& streamInfo() const override {
    if (upstream_request_.upstream_filter_state_ != nullptr) {
      return upstream_request_.streamInfo();
    }
    return upstream_request_.parent_.callbacks()->streamInfo();
  }
  // Route local replies through the upstream HTTP encoder filter chain and then to the router,
  // which handles them like an upstream response (retries included, see sentLocalReply()).
  // Otherwise, local replies are sent via the downstream HTTP filter manager and are not seen by
  // upstream HTTP filters. See UpstreamRequest::routeLocalReplyThroughFilterChain().
  void sendLocalReply(Http::Code code, absl::string_view body,
                      const std::function<void(Http::ResponseHeaderMap& headers)>& modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details) override {
    if (streamDestroyedOrReset()) {
      // A filter must not send a local reply after onDestroy() or a stream reset, for example
      // from a timer that it did not cancel. The upstream request may already be gone from the
      // router, so we drop the reply.
      return;
    }
    state().decoder_filter_chain_aborted_ = true;
    if (!upstream_request_.routeLocalReplyThroughFilterChain()) {
      state().encoder_filter_chain_aborted_ = true;
      state().encoder_filter_chain_complete_ = true;
      state().observed_encode_end_stream_ = true;
      if (!upstream_request_.parent_.downstreamResponseStarted()) {
        upstream_request_.commitStateToDownstream();
      }
      upstream_request_.parent_.callbacks()->sendLocalReply(code, body, modify_headers, grpc_status,
                                                            details);
      return;
    }
    upstream_request_.sent_local_reply_ = true;
    if (upstream_request_.per_try_timeout_ != nullptr) {
      upstream_request_.per_try_timeout_->disableTimer();
    }
    if (upstream_request_.per_try_idle_timeout_ != nullptr) {
      upstream_request_.per_try_idle_timeout_->disableTimer();
    }
    if (upstream_request_.max_stream_duration_timer_ != nullptr) {
      upstream_request_.max_stream_duration_timer_->disableTimer();
    }
    // The router handles the local reply like an upstream response and expects a host. If no host
    // has been selected yet, attribute the reply to the connection pool's host. `pool_success` is
    // false so that only retry_state_->onHostAttempted() runs: retry host predicates (for example
    // previous_hosts) see the host, but the host is not recorded with addUpstreamHostAttempted()
    // and the virtual cluster upstream_rq_total stat is not incremented.
    if (!upstream_request_.upstream_host_) {
      upstream_request_.onUpstreamHostSelected(upstream_request_.conn_pool_->host(),
                                               /*pool_success=*/false);
    }
    Http::FilterManager::sendLocalReply(code, body, modify_headers, grpc_status, details);
  }
  // Returns true if the decoder filter chain should stop (local reply sent, filter chain destroyed,
  // or stream reset).
  bool isAborted() { return streamDestroyedOrReset() || state().decoder_filter_chain_aborted_; }
  // Notifies all upstream callbacks that a host has been selected, returning true if the request
  // was aborted by one of them.
  bool notifyHostSelected() {
    // host is guaranteed non-null: createConnPool() returns nullptr when the host is null,
    // and the caller checks for that before creating the UpstreamRequest.
    Upstream::HostDescriptionConstSharedPtr host = upstream_request_.conn_pool_->host();
    ASSERT(host != nullptr);
    for (auto* callback : upstream_request_.upstream_callbacks_) {
      {
        // Defer any local reply sent from onHostSelected() until the callback returns, because
        // encoding the reply can complete or retry the upstream request and destroy the filters.
        DeferredLocalReplyScope defer_local_reply(*this);
        callback->onHostSelected(host);
      }
      if (isAborted() || upstream_request_.cleaned_up_) {
        return true;
      }
    }
    return false;
  }
  // Notifies all upstream callbacks that the upstream connection has been established, returning
  // true if the request was aborted by one of them.
  bool notifyUpstreamConnectionEstablished() {
    for (auto* callback : upstream_request_.upstream_callbacks_) {
      {
        // Defer any local reply sent from onUpstreamConnectionEstablished() until the callback
        // returns, while still allowing the callback to call continueDecoding().
        DeferredLocalReplyScope defer_local_reply(*this);
        callback->onUpstreamConnectionEstablished();
      }
      if (isAborted() || upstream_request_.cleaned_up_) {
        return true;
      }
    }
    return false;
  }
  UpstreamRequest& upstream_request_;

protected:
  // Upstream filter local replies record their response code details and LocalReplyOwner on the
  // upstream stream info only when routed through the upstream filter chain. They are copied to the
  // downstream stream info when the router forwards the reply, or by
  // UpstreamRequestFilterManagerCallbacks::resetStream() when the reply resets the stream instead.
  // That way a local reply that is retried does not leave stale state on the downstream stream.
  StreamInfo::StreamInfo& localReplyStreamInfo() override {
    return upstream_request_.localReplyStreamInfo();
  }
};

UpstreamRequest::UpstreamRequest(RouterFilterInterface& parent,
                                 std::unique_ptr<GenericConnPool>&& conn_pool,
                                 bool can_send_early_data, bool can_use_http3,
                                 bool enable_half_close)
    : parent_(parent), conn_pool_(std::move(conn_pool)),
      upstream_filter_state_(
          Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.upstream_http_filters_use_upstream_stream_info")
              ? std::make_shared<UpstreamFilterState>(
                    parent_.callbacks()->streamInfo().filterState())
              : nullptr),
      stream_info_(std::nullopt, parent_.callbacks()->dispatcher().timeSource(),
                   parent_.callbacks()->connection().has_value()
                       ? parent_.callbacks()->connection()->connectionInfoProviderSharedPtr()
                       : nullptr,
                   upstream_filter_state_ != nullptr
                       ? std::static_pointer_cast<StreamInfo::FilterState>(upstream_filter_state_)
                       : std::make_shared<StreamInfo::FilterStateImpl>(
                             StreamInfo::FilterState::LifeSpan::FilterChain)),
      start_time_(parent_.callbacks()->dispatcher().timeSource().monotonicTime()),
      record_timeout_budget_(parent_.cluster()->timeoutBudgetStats().has_value()),
      stream_options_({can_send_early_data, can_use_http3}), enable_half_close_(enable_half_close),
      route_local_reply_through_filter_chain_(
          Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain") &&
          parent_.routeUpstreamLocalReplyThroughFilterChain()) {
  // Get tracing config once and reuse it.
  auto tracing_config = parent_.callbacks()->tracingConfig();

  if (tracing_config.has_value()) {
    if (tracing_config->spawnUpstreamSpan() || parent_.config().start_child_span_) {
      span_ = parent_.callbacks()->activeSpan().spawnChild(
          tracing_config.value().get(),
          absl::StrCat("router ", parent.cluster()->observabilityName(), " egress"),
          parent_.callbacks()->dispatcher().timeSource().systemTime());
      if (parent.attemptCount() != 1) {
        // This is a retry request, add this metadata to span.
        span_->setTag(Tracing::Tags::get().RetryCount, std::to_string(parent.attemptCount() - 1));
      }
    }
  }

  // The router checks that the connection pool is non-null before creating the upstream request.
  auto upstream_host = conn_pool_->host();

  // Only inject trace context if propagation is not disabled.
  // When noContextPropagation is true, spans are still reported but trace context
  // headers (e.g., traceparent, X-B3-*) are not injected into upstream requests.
  const bool no_context_propagation =
      tracing_config.has_value() && tracing_config->noContextPropagation();

  if (!no_context_propagation) {
    Tracing::HttpTraceContext trace_context(*parent_.downstreamHeaders());
    Tracing::UpstreamContext upstream_context(upstream_host.get(),           // host_
                                              &upstream_host->cluster(),     // cluster_
                                              Tracing::ServiceType::Unknown, // service_type_
                                              false                          // async_client_span_
    );

    if (span_ != nullptr) {
      span_->injectContext(trace_context, upstream_context);
    } else {
      // No independent child span for current upstream request then inject the parent span's
      // tracing context into the request headers.
      // The injectContext() of the parent span may be called repeatedly when the request is
      // retried.
      parent_.callbacks()->activeSpan().injectContext(trace_context, upstream_context);
    }
  }

  auto& downstream_stream_info = parent_.callbacks()->streamInfo();
  stream_info_.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());
  stream_info_.route_ = parent_.callbacks()->routeSharedPtr();
  stream_info_.upstreamInfo()->setUpstreamHost(upstream_host);
  downstream_stream_info.setUpstreamInfo(stream_info_.upstreamInfo());

  stream_info_.healthCheck(downstream_stream_info.healthCheck());
  stream_info_.setIsShadow(downstream_stream_info.isShadow());
  if (const auto cluster_info = downstream_stream_info.upstreamClusterInfo()) {
    stream_info_.setUpstreamClusterInfo(downstream_stream_info.upstreamClusterInfoSharedPtr());
  }
  if (upstream_filter_state_ != nullptr) {
    stream_info_.setParentStreamInfo(downstream_stream_info);
    stream_info_.setDownstreamRemoteAddress(
        downstream_stream_info.downstreamAddressProvider().remoteAddress());
    stream_info_.vhost_ = downstream_stream_info.virtualHostSharedPtr();
    stream_info_.setAttemptCount(parent_.attemptCount());
    if (const auto& vcn = downstream_stream_info.virtualClusterName(); vcn.has_value()) {
      stream_info_.setVirtualClusterName(vcn);
    }
    if (auto stream_id_provider = downstream_stream_info.getStreamIdProvider();
        stream_id_provider.has_value()) {
      if (const auto id_view = stream_id_provider->toStringView(); id_view.has_value()) {
        stream_info_.setStreamIdProvider(
            std::make_shared<StreamInfo::StreamIdProviderImpl>(std::string(*id_view)));
      }
    }
    if (parent_.downstreamHeaders() != nullptr) {
      stream_info_.setRequestHeaders(*parent_.downstreamHeaders());
    }
    stream_info_.setDynamicMetadataTarget(&downstream_stream_info);
  }

  // Set up the upstream HTTP filter manager.
  filter_manager_callbacks_ = std::make_unique<UpstreamRequestFilterManagerCallbacks>(*this);
  filter_manager_ = std::make_unique<UpstreamFilterManager>(
      *filter_manager_callbacks_, parent_.callbacks()->dispatcher(), UpstreamRequest::connection(),
      parent_.callbacks()->streamId(), parent_.callbacks()->account(), true,
      parent_.callbacks()->bufferLimit(), *this);
  // Attempt to create custom cluster-specified filter chain
  bool created = filter_manager_->createFilterChain(*parent_.cluster()).created();

  if (!created) {
    // Attempt to create custom router-specified filter chain.
    created = filter_manager_->createFilterChain(parent_.config()).created();
  }
  if (!created) {
    // Neither cluster nor router have a custom filter chain; add the default
    // cluster filter chain, which only consists of the codec filter.
    created = filter_manager_->createFilterChain(defaultUpstreamHttpFilterChainFactory()).created();
  }
  // There will always be a codec filter present, which sets the upstream
  // interface. Fast-fail any tests that don't set up mocks correctly.
  ASSERT(created && upstream_interface_.has_value());
}

UpstreamRequest::~UpstreamRequest() { cleanUp(); }

void UpstreamRequest::cleanUp() {
  if (cleaned_up_) {
    return;
  }
  cleaned_up_ = true;

  filter_manager_->destroyFilters();

  if (span_ != nullptr) {
    auto tracing_config = parent_.callbacks()->tracingConfig();
    ASSERT(tracing_config.has_value());
    Tracing::HttpTracerUtility::finalizeUpstreamSpan(*span_, stream_info_,
                                                     tracing_config.value().get());
  }

  if (per_try_timeout_ != nullptr) {
    // Allows for testing.
    per_try_timeout_->disableTimer();
  }

  if (per_try_idle_timeout_ != nullptr) {
    // Allows for testing.
    per_try_idle_timeout_->disableTimer();
  }

  if (max_stream_duration_timer_ != nullptr) {
    max_stream_duration_timer_->disableTimer();
  }

  if (upstream_log_flush_timer_ != nullptr) {
    upstream_log_flush_timer_->disableTimer();
  }

  clearRequestEncoder();

  // If desired, fire the per-try histogram when the UpstreamRequest
  // completes. An upstream filter local reply never reached the upstream host,
  // so skip recording the per-try timeout budget for it.
  if (record_timeout_budget_ && !sent_local_reply_) {
    Event::Dispatcher& dispatcher = parent_.callbacks()->dispatcher();
    const MonotonicTime end_time = dispatcher.timeSource().monotonicTime();
    const std::chrono::milliseconds response_time =
        std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time_);
    Upstream::ClusterTimeoutBudgetStatsOptRef tb_stats = parent_.cluster()->timeoutBudgetStats();
    tb_stats->upstream_rq_timeout_budget_per_try_percent_used_.recordValue(
        FilterUtility::percentageOfTimeout(response_time, parent_.timeout().per_try_timeout_));
  }

  // Ditto for request/response size histograms.
  Upstream::ClusterRequestResponseSizeStatsOptRef req_resp_stats_opt =
      parent_.cluster()->requestResponseSizeStats();
  if (req_resp_stats_opt.has_value() && parent_.downstreamHeaders()) {
    auto& req_resp_stats = req_resp_stats_opt.ref();
    req_resp_stats.upstream_rq_headers_size_.recordValue(parent_.downstreamHeaders()->byteSize());
    req_resp_stats.upstream_rq_headers_count_.recordValue(parent_.downstreamHeaders()->size());
    req_resp_stats.upstream_rq_body_size_.recordValue(stream_info_.bytesSent());

    if (response_headers_size_.has_value()) {
      req_resp_stats.upstream_rs_headers_size_.recordValue(response_headers_size_.value());
      req_resp_stats.upstream_rs_headers_count_.recordValue(response_headers_count_.value());
      req_resp_stats.upstream_rs_body_size_.recordValue(stream_info_.bytesReceived());
    }
  }

  stream_info_.onRequestComplete();
  upstreamLog(AccessLog::AccessLogType::UpstreamEnd);
  if (upstream_filter_state_ != nullptr) {
    stream_info_.setDynamicMetadataTarget(nullptr);
    stream_info_.clearParentStreamInfo();
    stream_info_.clearRequestHeaders();
  }

  while (downstream_data_disabled_ != 0) {
    parent_.callbacks()->onDecoderFilterBelowWriteBufferLowWatermark();
    parent_.cluster()->trafficStats()->upstream_flow_control_drained_total_.inc();
    --downstream_data_disabled_;
  }
  // The upstream HTTP filter chain callbacks own headers/trailers while they are traversing the
  // filter chain. Make sure to not delete them immediately when the stream ends, as the stream
  // often ends during filter chain processing and it causes use-after-free violations.
  parent_.callbacks()->dispatcher().deferredDelete(std::move(filter_manager_callbacks_));
}

void UpstreamRequest::upstreamLog(AccessLog::AccessLogType access_log_type) {
  Formatter::Context log_context{parent_.downstreamHeaders(),
                                 upstream_headers_.get(),
                                 upstream_trailers_.get(),
                                 {},
                                 access_log_type};
  if (parent_.downstreamTrailers() != nullptr) {
    log_context.setRequestTrailers(*parent_.downstreamTrailers());
  }

  for (const auto& upstream_log : parent_.config().upstream_logs_) {
    upstream_log->log(log_context, stream_info_);
  }
}

// This is called by the FilterManager when all filters have processed 1xx headers. Forward them
// on to the router.
void UpstreamRequest::decode1xxHeaders(Http::ResponseHeaderMapPtr&& headers) {
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());

  ASSERT(Http::HeaderUtility::isSpecial1xx(*headers));
  addResponseHeadersStat(headers->byteSize(), headers->size());
  maybeHandleDeferredReadDisable();
  parent_.onUpstream1xxHeaders(std::move(headers), *this);
}

// This is called by the FilterManager when all filters have processed headers. Forward them
// on to the router.
void UpstreamRequest::decodeHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
  ASSERT(headers.get());
  ENVOY_STREAM_LOG(trace, "end_stream: {}, upstream response headers:\n{}", *parent_.callbacks(),
                   end_stream, *headers);
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());

  resetPerTryIdleTimer();

  // An upstream filter local reply was generated by Envoy, so it is not counted in the upstream
  // response size stats.
  if (!sent_local_reply_) {
    addResponseHeadersStat(headers->byteSize(), headers->size());
  }

  // We drop unsupported 1xx on the floor here. 101 upgrade headers need to be passed to the client
  // as part of the final response. Most 1xx headers are handled in onUpstream1xxHeaders.
  //
  // We could in principle handle other headers here, but this might result in the double invocation
  // of decodeHeaders() (once for informational, again for non-informational), which is likely an
  // easy to miss corner case in the filter and HCM contract.
  //
  // This filtering is done early in upstream request, unlike 100 coalescing which is performed in
  // the router filter, since the filtering only depends on the state of a single upstream, and we
  // don't want to confuse accounting such as onFirstUpstreamRxByteReceived() with informational
  // headers.
  const uint64_t response_code = Http::Utility::getResponseStatus(*headers);
  if (Http::CodeUtility::is1xx(response_code) &&
      response_code != enumToInt(Http::Code::SwitchingProtocols)) {
    return;
  }

  awaiting_headers_ = false;
  if (span_ != nullptr) {
    Tracing::HttpTracerUtility::onUpstreamResponseHeaders(*span_, headers.get());
  }
  if (!parent_.config().upstream_logs_.empty()) {
    upstream_headers_ = Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*headers);
  }
  stream_info_.setResponseCode(static_cast<uint32_t>(response_code));

  maybeHandleDeferredReadDisable();
  ASSERT(headers.get());

  parent_.onUpstreamHeaders(response_code, std::move(headers), *this, end_stream);
}

void UpstreamRequest::maybeHandleDeferredReadDisable() {
  // The count can only be non-zero while there is an upstream: the downstream watermark callbacks
  // that increment it are registered only while `upstream_` is set, and clearRequestEncoder()
  // resets it when the upstream is released (for example before an upstream filter local reply is
  // encoded).
  ASSERT(upstream_ != nullptr || deferred_read_disabling_count_ == 0);
  for (; deferred_read_disabling_count_ > 0; --deferred_read_disabling_count_) {
    // If the deferred read disabling count hasn't been cancelled out by read
    // enabling count so far, stop the upstream from reading the rest response.
    // Because readDisable keeps track of how many time it is called with
    // "true" or "false", here it has to be called with "true" the same number
    // of times as it would be called with "false" in the future.
    parent_.cluster()->trafficStats()->upstream_flow_control_paused_reading_total_.inc();
    upstream_->readDisable(true);
  }
}

void UpstreamRequest::decodeData(Buffer::Instance& data, bool end_stream) {
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());

  resetPerTryIdleTimer();
  // The body of an upstream filter local reply was not received from the upstream.
  if (!sent_local_reply_) {
    stream_info_.addBytesReceived(data.length());
  }
  if (committed_to_downstream_) {
    syncStreamInfoFieldsToDownstream();
  }
  parent_.onUpstreamData(data, *this, end_stream);
}

void UpstreamRequest::decodeTrailers(Http::ResponseTrailerMapPtr&& trailers) {
  ENVOY_STREAM_LOG(trace, "upstream response trailers:\n{}", *parent_.callbacks(), *trailers);
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());

  if (span_ != nullptr) {
    Tracing::HttpTracerUtility::onUpstreamResponseTrailers(*span_, trailers.get());
  }
  if (!parent_.config().upstream_logs_.empty()) {
    upstream_trailers_ = Http::createHeaderMap<Http::ResponseTrailerMapImpl>(*trailers);
  }
  if (committed_to_downstream_) {
    syncStreamInfoFieldsToDownstream();
  }
  parent_.onUpstreamTrailers(std::move(trailers), *this);
}

void UpstreamRequest::dumpState(std::ostream& os, int indent_level) const {
  const char* spaces = spacesForLevel(indent_level);
  os << spaces << "UpstreamRequest " << this << "\n";
  if (connection()) {
    const auto addressProvider = connection()->connectionInfoProviderSharedPtr();
    DUMP_DETAILS(addressProvider);
  }
  const Http::RequestHeaderMap* request_headers = parent_.downstreamHeaders();
  DUMP_DETAILS(request_headers);
  if (filter_manager_) {
    filter_manager_->dumpState(os, indent_level);
  }
}

const Route& UpstreamRequest::route() const { return *parent_.callbacks()->route(); }

StreamInfo::StreamInfo& UpstreamRequest::downstreamStreamInfo() {
  return parent_.callbacks()->streamInfo();
}

void UpstreamRequest::commitStateToDownstream() {
  if (upstream_filter_state_ == nullptr) {
    return;
  }
  auto& downstream_stream_info = parent_.callbacks()->streamInfo();
  downstream_stream_info.setUpstreamInfo(stream_info_.upstreamInfo());
  if (!committed_to_downstream_) {
    upstream_filter_state_->commitToDownstream();
  }
  syncStreamInfoFieldsToDownstream();
  committed_to_downstream_ = true;
}

void UpstreamRequest::syncStreamInfoFieldsToDownstream() {
  auto& downstream_stream_info = parent_.callbacks()->streamInfo();
  const auto flags = stream_info_.responseFlags();
  for (size_t i = synced_response_flags_count_; i < flags.size(); ++i) {
    const auto& flag = flags[i];
    if (std::find(router_set_response_flags_.begin(), router_set_response_flags_.end(), flag) !=
        router_set_response_flags_.end()) {
      continue;
    }
    if (!downstream_stream_info.hasResponseFlag(flag)) {
      downstream_stream_info.setResponseFlag(flag);
    }
  }
  synced_response_flags_count_ = flags.size();

  const absl::string_view custom_flags = stream_info_.customFlags();
  if (custom_flags.size() > synced_custom_flags_len_) {
    const absl::string_view unsynced = custom_flags.substr(synced_custom_flags_len_);
    for (absl::string_view flag : StringUtil::splitToken(unsynced, ",", false)) {
      downstream_stream_info.addCustomFlag(flag);
    }
    synced_custom_flags_len_ = custom_flags.size();
  }

  if (const auto& rc_details = stream_info_.responseCodeDetails();
      rc_details.has_value() && synced_response_code_details_ != *rc_details) {
    if (committed_to_downstream_ || !downstream_stream_info.responseCodeDetails().has_value()) {
      downstream_stream_info.setResponseCodeDetails(*rc_details);
    }
    synced_response_code_details_ = *rc_details;
  }

  const Tracing::Reason trace_reason = stream_info_.traceReason();
  if (trace_reason != synced_trace_reason_ && trace_reason != Tracing::Reason::NotTraceable) {
    if (committed_to_downstream_ ||
        downstream_stream_info.traceReason() == Tracing::Reason::NotTraceable) {
      downstream_stream_info.setTraceReason(trace_reason);
    }
    synced_trace_reason_ = trace_reason;
  }

  if (stream_info_.shouldDrainConnectionUponCompletion()) {
    downstream_stream_info.setShouldDrainConnectionUponCompletion(true);
  }
}

void UpstreamRequest::setRouterResponseFlag(StreamInfo::CoreResponseFlag flag) {
  router_set_response_flags_.push_back(flag);
  stream_info_.setResponseFlag(flag);
}

StreamInfo::StreamInfo& UpstreamRequest::localReplyStreamInfo() {
  return routeLocalReplyThroughFilterChain() ? stream_info_ : downstreamStreamInfo();
}

OptRef<Http::WebTransportSession> UpstreamRequest::downstreamWebTransportSession() {
  return parent_.callbacks()->webTransportSession();
}

OptRef<const Network::Connection> UpstreamRequest::connection() const {
  return parent_.callbacks()->connection();
}

void UpstreamRequest::decodeMetadata(Http::MetadataMapPtr&& metadata_map) {
  parent_.onUpstreamMetadata(std::move(metadata_map));
}

void UpstreamRequest::maybeEndDecode(bool end_stream) {
  if (end_stream) {
    upstreamTiming().onLastUpstreamRxByteReceived(parent_.callbacks()->dispatcher().timeSource());
  }
}

void UpstreamRequest::onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr host,
                                             bool pool_success) {
  StreamInfo::UpstreamInfo& upstream_info = *streamInfo().upstreamInfo();
  upstream_info.setUpstreamHost(host);
  upstream_host_ = host;
  parent_.onUpstreamHostSelected(host, pool_success);
}

void UpstreamRequest::acceptHeadersFromRouter(bool end_stream) {
  ASSERT(!router_sent_end_stream_);
  router_sent_end_stream_ = end_stream;

  // Make sure that when we are forwarding CONNECT payload we do not do so until
  // the upstream has accepted the CONNECT request.
  // This must be done before conn_pool->newStream, as onPoolReady un-pauses for CONNECT
  // termination.
  auto* headers = parent_.downstreamHeaders();
  if (headers->getMethodValue() == Http::Headers::get().MethodValues.Connect) {
    paused_for_connect_ = true;
    // If this is a websocket upgrade request, pause the request until the upstream sends
    // the 101 Switching Protocols response code. Using the else logic here to obey CONNECT
    // method which is expecting 2xx response.
  } else if (Http::Utility::isWebSocketUpgradeRequest(*headers)) {
    paused_for_websocket_ = true;

    // For websocket upgrades, we need to set up timeouts immediately
    // because the upstream request will be paused waiting for the upgrade response.
    if (!per_try_timeout_) {
      setupPerTryTimeout();
    }
    parent_.setupRouteTimeoutForWebsocketUpgrade();
  } else if (!end_stream &&
             Runtime::runtimeFeatureEnabled(
                 "envoy.reloadable_features.http_pause_generic_upgrade_request_body") &&
             Http::Utility::isUpgrade(*headers)) {
    // Pause proxying the payload of generic (non-WebSocket) upgrades until the upstream
    // accepts the upgrade.
    paused_for_generic_upgrade_ = true;
  }

  filter_manager_->requestHeadersInitialized();
  filter_manager_->streamInfo().setRequestHeaders(*parent_.downstreamHeaders());

  // Kick off creation of the upstream connection immediately upon receiving headers. In future it
  // may be possible for upstream HTTP filters to delay this, or influence connection creation, but
  // for now optimize for minimal latency and fetch the connection as soon as possible. As a first
  // step in that direction, upstream HTTP filters can inspect the selected host and abort the
  // request before the connection is initiated.
  auto* upstream_fm = static_cast<UpstreamFilterManager*>(filter_manager_.get());
  if (upstream_fm->notifyHostSelected()) {
    ENVOY_LOG(debug, "upstream request aborted during onHostSelected");
    return;
  }

  conn_pool_->newStream(this);

  // The connection pool can fail synchronously, e.g. when a circuit breaker overflows,
  // which resets this request and schedules it for deferred deletion before newStream()
  // returns. Deferred deletion synchronously runs deleteIsPending() -> cleanUp(), destroying
  // the upstream HTTP filter chain. Likewise, a synchronous onPoolReady() can abort the request
  // during onUpstreamConnectionEstablished(). Do not drive the filter chain any further.
  if (cleaned_up_ || upstream_fm->isAborted()) {
    ENVOY_STREAM_LOG(debug, "upstream request aborted during connection pool newStream",
                     *parent_.callbacks());
    return;
  }

  if (parent_.config().upstream_log_flush_interval_.has_value()) {
    upstream_log_flush_timer_ = parent_.callbacks()->dispatcher().createTimer([this]() -> void {
      // If the request is complete, we've already done the stream-end upstream log, and shouldn't
      // do the periodic log.
      if (!streamInfo().requestComplete().has_value()) {
        upstreamLog(AccessLog::AccessLogType::UpstreamPeriodic);
        resetUpstreamLogFlushTimer();
      }
      // Both downstream and upstream bytes meters may not be initialized when
      // the timer goes off, e.g. if it takes longer than the interval for a
      // connection to be initialized; check for nullptr.
      auto& downstream_bytes_meter = stream_info_.getDownstreamBytesMeter();
      auto& upstream_bytes_meter = stream_info_.getUpstreamBytesMeter();
      const SystemTime now = parent_.callbacks()->dispatcher().timeSource().systemTime();
      if (downstream_bytes_meter) {
        downstream_bytes_meter->takeUpstreamPeriodicLoggingSnapshot(now);
      }
      if (upstream_bytes_meter) {
        upstream_bytes_meter->takeUpstreamPeriodicLoggingSnapshot(now);
      }
    });

    resetUpstreamLogFlushTimer();
  }

  filter_manager_->decodeHeaders(*parent_.downstreamHeaders(), end_stream);
}

void UpstreamRequest::acceptDataFromRouter(Buffer::Instance& data, bool end_stream) {
  ASSERT(!router_sent_end_stream_);
  router_sent_end_stream_ = end_stream;

  filter_manager_->decodeData(data, end_stream);
}

void UpstreamRequest::acceptTrailersFromRouter(Http::RequestTrailerMap& trailers) {
  ASSERT(!router_sent_end_stream_);
  router_sent_end_stream_ = true;
  encode_trailers_ = true;

  filter_manager_->decodeTrailers(trailers);
}

void UpstreamRequest::acceptMetadataFromRouter(Http::MetadataMapPtr&& metadata_map_ptr) {
  filter_manager_->decodeMetadata(*metadata_map_ptr);
}

void UpstreamRequest::onResetStream(Http::StreamResetReason reason,
                                    absl::string_view transport_failure_reason) {
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());

  if (reason != Http::StreamResetReason::RemoteResetNoError) {
    if (span_ != nullptr) {
      // Add tags about reset.
      span_->setTag(Tracing::Tags::get().Error, Tracing::Tags::get().True);
      span_->setTag(Tracing::Tags::get().ErrorReason, Http::Utility::resetReasonToString(reason));
    }

    setRouterResponseFlag(Filter::streamResetReasonToResponseFlag(reason));
  }
  // For a reset caused by a connection to an internal listener, the codec supplies the
  // connection's transport failure reason. Record it, as onPoolFailure() does for a connection
  // that fails before the stream is attached to it. The EnvoyInternal check keeps non-internal
  // reset details (such as QUIC close details) from altering %UPSTREAM_TRANSPORT_FAILURE_REASON%.
  if (Http::Utility::isConnectionResetReason(reason) && !transport_failure_reason.empty() &&
      isInternalListenerAddress(stream_info_.upstreamInfo()->upstreamRemoteAddress()) &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.internal_listener_propagate_close_details")) {
    stream_info_.upstreamInfo()->setUpstreamTransportFailureReason(transport_failure_reason);
  }
  clearRequestEncoder();
  awaiting_headers_ = false;

  parent_.onUpstreamReset(reason, transport_failure_reason, *this);
}

void UpstreamRequest::resetStream() {
  if (conn_pool_->cancelAnyPendingStream()) {
    ENVOY_STREAM_LOG(debug, "canceled pool request", *parent_.callbacks());
    ASSERT(!upstream_);
  }

  // Don't reset the stream if we're already done with it, though still release the upstream
  // encoder and watermark subscriptions.
  if (upstreamTiming().last_upstream_tx_byte_sent_.has_value() &&
      upstreamTiming().last_upstream_rx_byte_received_.has_value()) {
    clearRequestEncoder();
    return;
  }

  if (span_ != nullptr) {
    // Add tags about the cancellation.
    span_->setTag(Tracing::Tags::get().Canceled, Tracing::Tags::get().True);
  }

  if (upstream_) {
    ENVOY_STREAM_LOG(debug, "resetting pool request", *parent_.callbacks());
    upstream_->resetStream();
    clearRequestEncoder();
  }
  reset_stream_ = true;
}

void UpstreamRequest::resetPerTryIdleTimer() {
  if (per_try_idle_timeout_ != nullptr && !sent_local_reply_) {
    per_try_idle_timeout_->enableTimer(parent_.timeout().per_try_idle_timeout_);
  }
}

void UpstreamRequest::resetUpstreamLogFlushTimer() {
  if (upstream_log_flush_timer_ != nullptr) {
    upstream_log_flush_timer_->enableTimer(parent_.config().upstream_log_flush_interval_.value());
  }
}

void UpstreamRequest::setupPerTryTimeout() {
  if (sent_local_reply_) {
    return;
  }
  ASSERT(!per_try_timeout_);
  if (parent_.timeout().per_try_timeout_.count() > 0) {
    per_try_timeout_ =
        parent_.callbacks()->dispatcher().createTimer([this]() -> void { onPerTryTimeout(); });
    per_try_timeout_->enableTimer(parent_.timeout().per_try_timeout_);
  }

  ASSERT(!per_try_idle_timeout_);
  if (parent_.timeout().per_try_idle_timeout_.count() > 0) {
    per_try_idle_timeout_ =
        parent_.callbacks()->dispatcher().createTimer([this]() -> void { onPerTryIdleTimeout(); });
    resetPerTryIdleTimer();
  }
}

void UpstreamRequest::onPerTryIdleTimeout() {
  ENVOY_STREAM_LOG(debug, "upstream per try idle timeout", *parent_.callbacks());
  if (per_try_timeout_) {
    // Disable the per try idle timer, so it does not trigger further retries
    per_try_timeout_->disableTimer();
  }
  setRouterResponseFlag(StreamInfo::CoreResponseFlag::StreamIdleTimeout);
  parent_.onPerTryIdleTimeout(*this);
}

void UpstreamRequest::onPerTryTimeout() {
  if (per_try_idle_timeout_) {
    // Delete the per try idle timer, so it does not trigger further retries.
    // The timer has to be deleted to prevent data flow from re-arming it.
    per_try_idle_timeout_.reset();
  }
  // If we've sent anything downstream, ignore the per try timeout and let the response continue
  // up to the global timeout
  if (!parent_.downstreamResponseStarted()) {
    ENVOY_STREAM_LOG(debug, "upstream per try timeout", *parent_.callbacks());

    setRouterResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout);
    parent_.onPerTryTimeout(*this);
  } else {
    ENVOY_STREAM_LOG(debug,
                     "ignored upstream per try timeout due to already started downstream response",
                     *parent_.callbacks());
  }
}

void UpstreamRequest::recordConnectionPoolCallbackLatency() {
  upstreamTiming().recordConnectionPoolCallbackLatency(
      start_time_, parent_.callbacks()->dispatcher().timeSource());
}

void UpstreamRequest::onPoolFailure(ConnectionPool::PoolFailureReason reason,
                                    absl::string_view transport_failure_reason,
                                    Upstream::HostDescriptionConstSharedPtr host) {
  recordConnectionPoolCallbackLatency();
  Http::StreamResetReason reset_reason = [](ConnectionPool::PoolFailureReason reason) {
    switch (reason) {
    case ConnectionPool::PoolFailureReason::Overflow:
      return Http::StreamResetReason::Overflow;
    case ConnectionPool::PoolFailureReason::RemoteConnectionFailure:
      return Http::StreamResetReason::RemoteConnectionFailure;
    case ConnectionPool::PoolFailureReason::LocalConnectionFailure:
      return Http::StreamResetReason::LocalConnectionFailure;
    case ConnectionPool::PoolFailureReason::Timeout:
      return Http::StreamResetReason::ConnectionTimeout;
    }
    PANIC_DUE_TO_CORRUPT_ENUM;
  }(reason);

  stream_info_.upstreamInfo()->setUpstreamTransportFailureReason(transport_failure_reason);

  // Mimic an upstream reset.
  onUpstreamHostSelected(host, false);
  onResetStream(reset_reason, transport_failure_reason);
}

void UpstreamRequest::onPoolReady(std::unique_ptr<GenericUpstream>&& upstream,
                                  Upstream::HostDescriptionConstSharedPtr host,
                                  const Network::ConnectionInfoProvider& address_provider,
                                  StreamInfo::StreamInfo& info,
                                  std::optional<Http::Protocol> protocol) {
  // This may be called under an existing ScopeTrackerScopeState but it will unwind correctly.
  ScopeTrackerScopeState scope(&parent_.callbacks()->scope(), parent_.callbacks()->dispatcher());
  ENVOY_STREAM_LOG(debug, "pool ready", *parent_.callbacks());
  recordConnectionPoolCallbackLatency();
  upstream_ = std::move(upstream);
  had_upstream_ = true;
  // Have the upstream use the account of the downstream.
  upstream_->setAccount(parent_.callbacks()->account());

  host->outlierDetector().putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess);

  if (protocol) {
    stream_info_.protocol(protocol.value());
  } else {
    // We only pause for CONNECT and upgrades for HTTP upstreams. If this is a non-HTTP
    // upstream (e.g. TCP for CONNECT termination or UDP for CONNECT-UDP termination), unpause.
    paused_for_connect_ = false;
    paused_for_websocket_ = false;
    paused_for_generic_upgrade_ = false;
  }

  StreamInfo::UpstreamInfo& upstream_info = *stream_info_.upstreamInfo();
  if (info.upstreamInfo()) {
    auto& upstream_timing = info.upstreamInfo()->upstreamTiming();
    upstreamTiming().upstream_connect_start_ = upstream_timing.upstream_connect_start_;
    upstreamTiming().upstream_connect_complete_ = upstream_timing.upstream_connect_complete_;
    upstreamTiming().upstream_handshake_complete_ = upstream_timing.upstream_handshake_complete_;
    upstream_info.setUpstreamNumStreams(info.upstreamInfo()->upstreamNumStreams());
  }

  // Upstream HTTP filters might have already created/set a filter state.
  const StreamInfo::FilterStateSharedPtr& filter_state = info.filterState();
  if (!filter_state) {
    upstream_info.setUpstreamFilterState(
        std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Request));
  } else {
    upstream_info.setUpstreamFilterState(filter_state);
  }
  upstream_info.setUpstreamLocalAddress(address_provider.localAddress());
  upstream_info.setUpstreamRemoteAddress(address_provider.remoteAddress());
  upstream_info.setUpstreamSslConnection(info.downstreamAddressProvider().sslConnection());

  // Invoke the onUpstreamHostSelected after setting ssl_connection_info_ in upstream_info.
  // This is because the onUpstreamHostSelected callback may need to access the ssl_connection_info
  // to determine the scheme of the upstream connection.
  onUpstreamHostSelected(host, true);

  if (info.downstreamAddressProvider().connectionID().has_value()) {
    uint64_t connection_id = info.downstreamAddressProvider().connectionID().value();
    upstream_info.setUpstreamConnectionId(connection_id);
  }

  if (info.downstreamAddressProvider().interfaceName().has_value()) {
    upstream_info.setUpstreamInterfaceName(
        info.downstreamAddressProvider().interfaceName().value());
  }

  stream_info_.setUpstreamBytesMeter(upstream_->bytesMeter());
  StreamInfo::StreamInfo::syncUpstreamAndDownstreamBytesMeter(parent_.callbacks()->streamInfo(),
                                                              stream_info_);
  if (protocol) {
    upstream_info.setUpstreamProtocol(protocol.value());
  }

  if (parent_.downstreamEndStream() && !per_try_timeout_) {
    setupPerTryTimeout();
  } else {
    create_per_try_timeout_on_request_complete_ = true;
  }

  // Make sure the connection manager will inform the downstream watermark manager when the
  // downstream buffers are overrun. This may result in immediate watermark callbacks referencing
  // the encoder.
  parent_.callbacks()->addDownstreamWatermarkCallbacks(downstream_watermark_manager_);

  std::optional<std::chrono::milliseconds> max_stream_duration;
  if (parent_.dynamicMaxStreamDuration().has_value()) {
    max_stream_duration = parent_.dynamicMaxStreamDuration().value();
  } else if (upstream_host_->cluster()
                 .httpProtocolOptions()
                 .commonHttpProtocolOptions()
                 .has_max_stream_duration()) {
    max_stream_duration = std::chrono::milliseconds(
        DurationUtil::durationToMilliseconds(upstream_host_->cluster()
                                                 .httpProtocolOptions()
                                                 .commonHttpProtocolOptions()
                                                 .max_stream_duration()));
  }
  if (max_stream_duration.has_value() && max_stream_duration->count()) {
    max_stream_duration_timer_ = parent_.callbacks()->dispatcher().createTimer(
        [this]() -> void { onStreamMaxDurationReached(); });
    max_stream_duration_timer_->enableTimer(*max_stream_duration);
  }

  const auto* route_entry = route().routeEntry();
  if (route_entry->autoHostRewrite() && !host->hostname().empty()) {
    Http::Utility::updateAuthority(*parent_.downstreamHeaders(), host->hostname(),
                                   route_entry->appendXfh(),
                                   !parent_.config().suppress_envoy_headers_);
  }

  stream_info_.setRequestHeaders(*parent_.downstreamHeaders());

  if (parent_.config().flush_upstream_log_on_upstream_stream_) {
    upstreamLog(AccessLog::AccessLogType::UpstreamPoolReady);
  }

  if (address_provider.connectionID() && stream_info_.downstreamAddressProvider().connectionID()) {
    ENVOY_LOG(debug, "Attached upstream connection [C{}] to downstream connection [C{}]",
              address_provider.connectionID().value(),
              stream_info_.downstreamAddressProvider().connectionID().value());
  }

  auto* upstream_fm = static_cast<UpstreamFilterManager*>(filter_manager_.get());
  if (upstream_fm->notifyUpstreamConnectionEstablished()) {
    ENVOY_LOG(debug, "upstream request aborted during onUpstreamConnectionEstablished");
    return;
  }
}

UpstreamToDownstream& UpstreamRequest::upstreamToDownstream() { return *upstream_interface_; }

void UpstreamRequest::onStreamMaxDurationReached() {
  upstream_host_->cluster().trafficStats()->upstream_rq_max_duration_reached_.inc();

  // The upstream had closed then try to retry along with retry policy.
  parent_.onStreamMaxDurationReached(*this);
}

void UpstreamRequest::clearRequestEncoder() {
  // Before clearing the encoder, unsubscribe from callbacks.
  if (upstream_) {
    parent_.callbacks()->removeDownstreamWatermarkCallbacks(downstream_watermark_manager_);
  }
  // Drop read disables deferred for the upstream being released. Response headers can still arrive
  // afterwards from an upstream filter local reply, and must not call readDisable() on a null
  // upstream.
  deferred_read_disabling_count_ = 0;
  upstream_.reset();
}

void UpstreamRequest::readDisableOrDefer(bool disable) {
  if (disable) {
    // See comments on deferred_read_disabling_count_ for when we do and don't defer.
    if (parent_.downstreamResponseStarted()) {
      // The downstream connection is overrun. Pause reads from upstream.
      // If there are multiple calls to readDisable either the codec (H2) or the
      // underlying Network::Connection (H1) will handle reference counting.
      parent_.cluster()->trafficStats()->upstream_flow_control_paused_reading_total_.inc();
      upstream_->readDisable(disable);
    } else {
      ++deferred_read_disabling_count_;
    }
    return;
  }

  // One source of connection blockage has buffer available.
  if (deferred_read_disabling_count_ > 0) {
    ASSERT(!parent_.downstreamResponseStarted());
    // Cancel out an existing deferred read disabling.
    --deferred_read_disabling_count_;
    return;
  }
  ASSERT(parent_.downstreamResponseStarted());
  // Pass this on to the stream, which
  // will resume reads if this was the last remaining high watermark.
  parent_.cluster()->trafficStats()->upstream_flow_control_resumed_reading_total_.inc();
  upstream_->readDisable(disable);
}

void UpstreamRequest::DownstreamWatermarkManager::onAboveWriteBufferHighWatermark() {
  ASSERT(parent_.upstream_);
  parent_.readDisableOrDefer(true);
}

void UpstreamRequest::DownstreamWatermarkManager::onBelowWriteBufferLowWatermark() {
  ASSERT(parent_.upstream_);
  parent_.readDisableOrDefer(false);
}

void UpstreamRequest::disableDataFromDownstreamForFlowControl() {
  parent_.cluster()->trafficStats()->upstream_flow_control_backed_up_total_.inc();
  parent_.callbacks()->onDecoderFilterAboveWriteBufferHighWatermark();
  ++downstream_data_disabled_;
}

void UpstreamRequest::enableDataFromDownstreamForFlowControl() {
  parent_.cluster()->trafficStats()->upstream_flow_control_drained_total_.inc();
  parent_.callbacks()->onDecoderFilterBelowWriteBufferLowWatermark();
  ASSERT(downstream_data_disabled_ != 0);
  if (downstream_data_disabled_ > 0) {
    --downstream_data_disabled_;
  }
}

Http::RequestHeaderMapOptRef UpstreamRequestFilterManagerCallbacks::requestHeaders() {
  return {*upstream_request_.parent_.downstreamHeaders()};
}

Http::RequestTrailerMapOptRef UpstreamRequestFilterManagerCallbacks::requestTrailers() {
  if (upstream_request_.parent_.downstreamTrailers()) {
    return {*upstream_request_.parent_.downstreamTrailers()};
  }
  if (trailers_) {
    return {*trailers_};
  }
  return {};
}

const ScopeTrackedObject& UpstreamRequestFilterManagerCallbacks::scope() {
  return upstream_request_.parent_.callbacks()->scope();
}

OptRef<const Tracing::Config> UpstreamRequestFilterManagerCallbacks::tracingConfig() const {
  return upstream_request_.parent_.callbacks()->tracingConfig();
}

OptRef<Http::WebTransportSession>
UpstreamRequestFilterManagerCallbacks::downstreamWebTransportSession() {
  return upstream_request_.parent_.callbacks()->webTransportSession();
}

Tracing::Span& UpstreamRequestFilterManagerCallbacks::activeSpan() {
  return upstream_request_.parent_.callbacks()->activeSpan();
}

void UpstreamRequest::copyLocalReplyStreamInfoToDownstream(
    StreamInfo::StreamInfo& downstream_stream_info) {
  if (stream_info_.filterState()->hasIndexedData(StreamInfo::FilterStateIndex::LocalReplyOwner) &&
      !downstream_stream_info.filterState()->hasIndexedData(
          StreamInfo::FilterStateIndex::LocalReplyOwner)) {
    downstream_stream_info.filterState()->setIndexedData(
        StreamInfo::FilterStateIndex::LocalReplyOwner,
        stream_info_.filterState()->getIndexedDataSharedMutableGeneric(
            StreamInfo::FilterStateIndex::LocalReplyOwner),
        StreamInfo::FilterState::LifeSpan::FilterChain);
  }
  if (stream_info_.hasResponseFlag(StreamInfo::CoreResponseFlag::DownstreamProtocolError)) {
    downstream_stream_info.setResponseFlag(StreamInfo::CoreResponseFlag::DownstreamProtocolError);
  }
}

void UpstreamRequestFilterManagerCallbacks::resetStream(
    Http::StreamResetReason reset_reason, absl::string_view transport_failure_reason) {
  // The filter manager needs to disambiguate between a filter-driven reset,
  // which should force reset the stream, and a codec driven reset, which should
  // tell the router the stream reset, and let the router make the decision to
  // send a local reply, or retry the stream.
  bool is_codec_error = absl::StrContains(transport_failure_reason, "codec_error");
  if (reset_reason == Http::StreamResetReason::LocalReset && !is_codec_error) {
    upstream_request_.commitStateToDownstream();
    // An upstream filter local reply resets the stream instead of reaching the router when the
    // response has already started, or when a filter asks for a reset in onLocalReply(). The router
    // would otherwise copy the local reply's metadata to the downstream stream, so do it here.
    if (upstream_request_.sentLocalReply()) {
      auto& downstream_info = upstream_request_.parent_.callbacks()->streamInfo();
      const auto& details = upstream_request_.streamInfo().responseCodeDetails();
      if (details.has_value()) {
        downstream_info.setResponseCodeDetails(*details);
      }
      upstream_request_.copyLocalReplyStreamInfoToDownstream(downstream_info);
    }
    upstream_request_.parent_.callbacks()->resetStream();
    return;
  }
  return upstream_request_.onResetStream(reset_reason, transport_failure_reason);
}

OptRef<const Upstream::ClusterInfo> UpstreamRequestFilterManagerCallbacks::clusterInfo() {
  return upstream_request_.parent_.callbacks()->clusterInfo();
}

Upstream::ClusterInfoConstSharedPtr UpstreamRequestFilterManagerCallbacks::clusterInfoSharedPtr() {
  return upstream_request_.parent_.callbacks()->clusterInfoSharedPtr();
}

Http::Http1StreamEncoderOptionsOptRef
UpstreamRequestFilterManagerCallbacks::http1StreamEncoderOptions() {
  return upstream_request_.parent_.callbacks()->http1StreamEncoderOptions();
}

void UpstreamRequestFilterManagerCallbacks::disableRouteTimeoutForWebsocketUpgrade() {
  upstream_request_.parent_.disableRouteTimeoutForWebsocketUpgrade();
}

void UpstreamRequestFilterManagerCallbacks::disablePerTryTimeoutForWebsocketUpgrade() {
  // Disable the per-try timeout and idle timeout timers once websocket upgrade succeeds.
  // This mirrors the behavior for route timeout disabling in upgrades.
  upstream_request_.disablePerTryTimeoutForWebsocketUpgrade();
}

void UpstreamRequest::disablePerTryTimeoutForWebsocketUpgrade() {
  // Disable and clear per-try timers so they do not fire after websocket upgrade.
  if (per_try_timeout_ != nullptr) {
    per_try_timeout_->disableTimer();
    per_try_timeout_.reset();
  }
  if (per_try_idle_timeout_ != nullptr) {
    per_try_idle_timeout_->disableTimer();
    per_try_idle_timeout_.reset();
  }
}

} // namespace Router
} // namespace Envoy
