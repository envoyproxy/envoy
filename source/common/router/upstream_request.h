#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.validate.h"
#include "envoy/http/codec.h"
#include "envoy/http/codes.h"
#include "envoy/http/conn_pool.h"
#include "envoy/http/filter.h"
#include "envoy/stats/scope.h"
#include "envoy/tcp/conn_pool.h"

#include "source/common/buffer/watermark_buffer.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/hash.h"
#include "source/common/common/hex.h"
#include "source/common/common/linked_object.h"
#include "source/common/common/logger.h"
#include "source/common/config/well_known_names.h"
#include "source/common/http/filter_manager.h"
#include "source/common/router/upstream_filter_state.h"
#include "source/common/router/upstream_to_downstream_impl_base.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tracing/null_span_impl.h"
#include "source/extensions/filters/http/common/factory_base.h"

namespace Envoy {
namespace Router {

class GenericUpstream;
class GenericConnectionPoolCallbacks;
class RouterFilterInterface;
class UpstreamRequest;
class UpstreamRequestFilterManagerCallbacks;
class UpstreamFilterManager;
class UpstreamCodecFilter;

/**
 * Per-attempt StreamInfo for UpstreamRequest. Inherits XFF-overridden downstream remote address
 * support and delegates DynamicMetadata directly to the downstream StreamInfo without adding
 * fields to StreamInfo::StreamInfoImpl.
 */
class UpstreamStreamInfo : public Http::OverridableRemoteConnectionInfoSetterStreamInfo {
public:
  using Http::OverridableRemoteConnectionInfoSetterStreamInfo::
      OverridableRemoteConnectionInfoSetterStreamInfo;

  envoy::config::core::v3::Metadata& dynamicMetadata() override {
    if (dynamic_metadata_target_ != nullptr) {
      return dynamic_metadata_target_->dynamicMetadata();
    }
    return StreamInfoImpl::dynamicMetadata();
  }
  const envoy::config::core::v3::Metadata& dynamicMetadata() const override {
    if (dynamic_metadata_target_ != nullptr) {
      return std::as_const(*dynamic_metadata_target_).dynamicMetadata();
    }
    return StreamInfoImpl::dynamicMetadata();
  }

  void setDynamicMetadata(const std::string& name, const Protobuf::Struct& value) override {
    if (dynamic_metadata_target_ != nullptr) {
      dynamic_metadata_target_->setDynamicMetadata(name, value);
      return;
    }
    StreamInfoImpl::setDynamicMetadata(name, value);
  }

  void setDynamicTypedMetadata(const std::string& name, const Protobuf::Any& value) override {
    if (dynamic_metadata_target_ != nullptr) {
      dynamic_metadata_target_->setDynamicTypedMetadata(name, value);
      return;
    }
    StreamInfoImpl::setDynamicTypedMetadata(name, value);
  }

  void setDynamicMetadataTarget(Envoy::StreamInfo::StreamInfo* target) {
    dynamic_metadata_target_ = target;
  }

private:
  Envoy::StreamInfo::StreamInfo* dynamic_metadata_target_{nullptr};
};

/* The Upstream request is the base class for forwarding HTTP upstream.
 *
 * On the new request path, payload (headers/body/metadata/data) still arrives via
 * the accept[X]fromRouter functions. Said data is immediately passed off to the
 * UpstreamFilterManager, which passes each item through the filter chain until
 * it arrives at the last filter in the chain, the UpstreamCodecFilter. If the upstream
 * stream is not established, the UpstreamCodecFilter returns StopAllIteration, and the
 * FilterManager will buffer data, using watermarks to push back to the router
 * filter if buffers become overrun. When an upstream connection is established,
 * the UpstreamCodecFilter will send data upstream.
 *
 * On the new response path, payload arrives from upstream via the UpstreamCodecFilter's
 * CodecBridge. It is passed off directly to the FilterManager, traverses the
 * filter chain, and completion is signaled via the
 * UpstreamRequestFilterManagerCallbacks's encode[X] functions. These somewhat
 * confusingly pass through the UpstreamRequest's legacy decode[X] functions
 * (required due to the UpstreamToDownstream interface, but will be renamed once
 * the classic mode is deprecated), and are finally passed to the router via the
 * RouterFilterInterface onUpstream[X] functions.
 *
 * There is some required communication between the UpstreamRequest and
 * UpstreamCodecFilter. This is accomplished via the UpstreamStreamFilterCallbacks
 * interface, with the UpstreamFilterManager acting as intermediary.
 *
 */
class UpstreamRequest : public Logger::Loggable<Logger::Id::router>,
                        public UpstreamToDownstreamImplBase,
                        public LinkedObject<UpstreamRequest>,
                        public GenericConnectionPoolCallbacks,
                        public Event::DeferredDeletable {
public:
  UpstreamRequest(RouterFilterInterface& parent, std::unique_ptr<GenericConnPool>&& conn_pool,
                  bool can_send_early_data, bool can_use_http3, bool enable_half_close);
  ~UpstreamRequest() override;
  void deleteIsPending() override { cleanUp(); }

  // To be called from the destructor, or prior to deferred delete.
  void cleanUp();

  virtual void acceptHeadersFromRouter(bool end_stream);
  virtual void acceptDataFromRouter(Buffer::Instance& data, bool end_stream);
  void acceptTrailersFromRouter(Http::RequestTrailerMap& trailers);
  void acceptMetadataFromRouter(Http::MetadataMapPtr&& metadata_map_ptr);

  virtual void resetStream();
  void setupPerTryTimeout();
  void maybeEndDecode(bool end_stream);
  void onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr host, bool pool_success);

  // Http::StreamDecoder
  void decodeData(Buffer::Instance& data, bool end_stream) override;
  void decodeMetadata(Http::MetadataMapPtr&& metadata_map) override;

  // UpstreamToDownstream (Http::ResponseDecoder)
  void decode1xxHeaders(Http::ResponseHeaderMapPtr&& headers) override;
  void decodeHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) override;
  void decodeTrailers(Http::ResponseTrailerMapPtr&& trailers) override;
  void dumpState(std::ostream& os, int indent_level) const override;
  // Reaches the downstream stream's WebTransport session via the router's downstream
  // StreamDecoderFilterCallbacks. Note: in the usual filter-chain path the codec sees
  // UpstreamCodecFilter::CodecBridge rather than this decoder; this override covers direct uses of
  // UpstreamRequest as the decoder.
  OptRef<Http::WebTransportSession> downstreamWebTransportSession() override;

  // UpstreamToDownstream (Http::StreamCallbacks)
  void onResetStream(Http::StreamResetReason reason,
                     absl::string_view transport_failure_reason) override;
  void onAboveWriteBufferHighWatermark() override { disableDataFromDownstreamForFlowControl(); }
  void onBelowWriteBufferLowWatermark() override { enableDataFromDownstreamForFlowControl(); }
  // UpstreamToDownstream
  const Route& route() const override;
  OptRef<const Network::Connection> connection() const override;
  const Http::ConnectionPool::Instance::StreamOptions& upstreamStreamOptions() const override {
    return stream_options_;
  }

  void disableDataFromDownstreamForFlowControl();
  void enableDataFromDownstreamForFlowControl();

  // GenericConnPool
  void onPoolFailure(ConnectionPool::PoolFailureReason reason,
                     absl::string_view transport_failure_reason,
                     Upstream::HostDescriptionConstSharedPtr host) override;
  void onPoolReady(std::unique_ptr<GenericUpstream>&& upstream,
                   Upstream::HostDescriptionConstSharedPtr host,
                   const Network::ConnectionInfoProvider& address_provider,
                   StreamInfo::StreamInfo& info, std::optional<Http::Protocol> protocol) override;
  UpstreamToDownstream& upstreamToDownstream() override;

  void clearRequestEncoder();
  void onStreamMaxDurationReached();

  // Either disable upstream reading immediately or defer it and keep tracking
  // of how many read disabling has happened.
  void readDisableOrDefer(bool disable);
  // Called upon receiving the first response headers from the upstream. And
  // applies read disabling to it if there is any pending read disabling.
  void maybeHandleDeferredReadDisable();

  struct DownstreamWatermarkManager : public Http::DownstreamWatermarkCallbacks {
    DownstreamWatermarkManager(UpstreamRequest& parent) : parent_(parent) {}

    // Http::DownstreamWatermarkCallbacks
    void onBelowWriteBufferLowWatermark() override;
    void onAboveWriteBufferHighWatermark() override;

    UpstreamRequest& parent_;
  };

  void readEnable();

  // Getters and setters
  Upstream::HostDescriptionOptConstRef upstreamHost() {
    return makeOptRefFromPtr(upstream_host_.get());
  }
  void outlierDetectionTimeoutRecorded(bool recorded) {
    outlier_detection_timeout_recorded_ = recorded;
  }
  bool outlierDetectionTimeoutRecorded() { return outlier_detection_timeout_recorded_; }
  void retried(bool value) { retried_ = value; }
  bool retried() { return retried_; }
  bool grpcRqSuccessDeferred() { return grpc_rq_success_deferred_; }
  void grpcRqSuccessDeferred(bool deferred) { grpc_rq_success_deferred_ = deferred; }
  void upstreamCanary(bool value) { upstream_canary_ = value; }
  bool upstreamCanary() { return upstream_canary_; }
  bool awaitingHeaders() { return awaiting_headers_; }
  void recordTimeoutBudget(bool value) { record_timeout_budget_ = value; }
  bool createPerTryTimeoutOnRequestComplete() {
    return create_per_try_timeout_on_request_complete_;
  }
  bool encodeComplete() const { return router_sent_end_stream_; }
  // Exposes streamInfo for the upstream stream.
  StreamInfo::StreamInfo& streamInfo() { return stream_info_; }
  // Exposes streamInfo for the downstream stream.
  StreamInfo::StreamInfo& downstreamStreamInfo();
  // Commits per-attempt FilterChain FilterState and StreamInfo flags/details to the downstream
  // StreamInfo.
  void commitStateToDownstream();
  bool hadUpstream() const { return had_upstream_; }
  // Returns true if an upstream HTTP filter sent a local reply on this request. The response that
  // the router then receives from this request was generated by Envoy, not by the upstream host, so
  // the router does not count it toward host health, outlier detection, or upstream stats, and
  // keeps the filter's response code details. It can still be retried.
  bool sentLocalReply() const { return sent_local_reply_; }
  // Returns true if a local reply from an upstream HTTP filter goes through the upstream HTTP
  // filter chain and then to the router. Latched at construction from the
  // `envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain` runtime guard
  // and RouterFilterInterface::routeUpstreamLocalReplyThroughFilterChain().
  bool routeLocalReplyThroughFilterChain() const { return route_local_reply_through_filter_chain_; }
  // Returns the stream info that records the response flags and details of an upstream HTTP filter
  // local reply. This is the upstream stream info if routeLocalReplyThroughFilterChain() is true,
  // and the downstream stream info otherwise.
  StreamInfo::StreamInfo& localReplyStreamInfo();
  // Copies local-reply metadata recorded on the upstream StreamInfo (LocalReplyOwner and
  // DownstreamProtocolError) to the downstream StreamInfo when the local reply is forwarded or
  // resets the downstream stream.
  void copyLocalReplyStreamInfoToDownstream(StreamInfo::StreamInfo& downstream_stream_info);
  // Disable per-try timeouts for websocket upgrades after successful handshake
  void disablePerTryTimeoutForWebsocketUpgrade();

private:
  friend class UpstreamFilterManager;
  friend class UpstreamCodecFilter;
  friend class UpstreamRequestFilterManagerCallbacks;
  StreamInfo::UpstreamTiming& upstreamTiming() {
    return stream_info_.upstreamInfo()->upstreamTiming();
  }
  // Records the latency from when the upstream request was first created to
  // when the pool callback fires. This latency can be useful to track excessive
  // queuing.
  void recordConnectionPoolCallbackLatency();

  void addResponseHeadersStat(uint64_t size, size_t count) {
    response_headers_size_ = response_headers_size_.value_or(0) + size;
    response_headers_count_ = response_headers_count_.value_or(0) + count;
  }
  void resetPerTryIdleTimer();
  void onPerTryTimeout();
  void onPerTryIdleTimeout();
  void upstreamLog(AccessLog::AccessLogType access_log_type);
  void resetUpstreamLogFlushTimer();
  void setRouterResponseFlag(StreamInfo::CoreResponseFlag flag);
  void syncStreamInfoFieldsToDownstream();

  RouterFilterInterface& parent_;
  std::unique_ptr<GenericConnPool> conn_pool_;
  Event::TimerPtr per_try_timeout_;
  Event::TimerPtr per_try_idle_timeout_;
  std::unique_ptr<GenericUpstream> upstream_;
  std::optional<Http::StreamResetReason> deferred_reset_reason_;
  Upstream::HostDescriptionConstSharedPtr upstream_host_;
  DownstreamWatermarkManager downstream_watermark_manager_{*this};
  Tracing::SpanPtr span_;
  std::shared_ptr<UpstreamFilterState> upstream_filter_state_;
  absl::InlinedVector<StreamInfo::ResponseFlag, 2> router_set_response_flags_;
  std::optional<std::string> synced_response_code_details_;
  size_t synced_response_flags_count_{0};
  size_t synced_custom_flags_len_{0};
  UpstreamStreamInfo stream_info_;
  const MonotonicTime start_time_;
  // This is wrapped in an optional, since we want to avoid computing zero size headers when in
  // reality we just didn't get a response back.
  std::optional<uint64_t> response_headers_size_;
  std::optional<size_t> response_headers_count_;
  // Copies of upstream headers/trailers. These are only set if upstream
  // access logging is configured.
  Http::ResponseHeaderMapPtr upstream_headers_;
  Http::ResponseTrailerMapPtr upstream_trailers_;
  OptRef<UpstreamToDownstream> upstream_interface_;
  std::list<Http::UpstreamCallbacks*> upstream_callbacks_;

  Event::TimerPtr max_stream_duration_timer_;

  // Per-stream access log flush duration. This timer is enabled once when the stream is created
  // and will log to all access logs once per trigger.
  Event::TimerPtr upstream_log_flush_timer_;

  std::unique_ptr<UpstreamRequestFilterManagerCallbacks> filter_manager_callbacks_;
  std::unique_ptr<Http::FilterManager> filter_manager_;

  // The number of outstanding readDisable to be called with parameter value true.
  // When downstream send buffers get above high watermark before response headers arrive, we
  // increment this counter instead of immediately calling readDisable on upstream stream. This is
  // to avoid the upstream request from being spuriously retried or reset because of upstream
  // timeouts while upstream stream is readDisabled by downstream but the response has actually
  // arrived from upstream. See https://github.com/envoyproxy/envoy/issues/25901. During the
  // deferring period, if the downstream buffer gets below low watermark, this counter gets
  // decremented. Once the response headers arrive, call readDisable the number of times as the
  // remaining value of this counter.
  size_t deferred_read_disabling_count_{0};

  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  // Tracks the number of times the flow of data from downstream has been disabled.
  uint32_t downstream_data_disabled_{};
  bool upstream_canary_ : 1 = false;
  bool router_sent_end_stream_ : 1 = false;
  bool encode_trailers_ : 1 = false;
  bool retried_ : 1 = false;
  bool awaiting_headers_ : 1 = true;
  bool outlier_detection_timeout_recorded_ : 1 = false;
  // Tracks whether we deferred a per try timeout because the downstream request
  // had not been completed yet.
  bool create_per_try_timeout_on_request_complete_ : 1 = false;
  // True if the CONNECT headers have been sent but proxying payload is paused
  // waiting for response headers.
  bool paused_for_connect_ : 1 = false;
  bool paused_for_websocket_ : 1 = false;
  // True if generic (non-WebSocket) upgrade headers have been sent but proxying payload is
  // paused waiting for the upstream to accept the upgrade.
  bool paused_for_generic_upgrade_ : 1 = false;
  bool reset_stream_ : 1 = false;

  // Sentinel to indicate if timeout budget tracking is configured for the cluster,
  // and if so, if the per-try histogram should record a value.
  bool record_timeout_budget_ : 1;
  // Track if one time clean up has been performed.
  bool cleaned_up_ : 1 = false;
  bool had_upstream_ : 1 = false;
  Http::ConnectionPool::Instance::StreamOptions stream_options_;
  Tracing::Reason synced_trace_reason_{Tracing::Reason::NotTraceable};
  bool grpc_rq_success_deferred_ : 1 = false;
  bool enable_half_close_ : 1;
  bool committed_to_downstream_ : 1 = false;
  // Latched at construction from the runtime guard and parent_. See
  // routeLocalReplyThroughFilterChain().
  const bool route_local_reply_through_filter_chain_ : 1;
  // Set when an upstream HTTP filter sends a local reply through the upstream filter chain. See
  // sentLocalReply().
  bool sent_local_reply_ : 1 = false;
};

class UpstreamRequestFilterManagerCallbacks : public Http::FilterManagerCallbacks,
                                              public Event::DeferredDeletable,
                                              public Http::UpstreamStreamFilterCallbacks {
public:
  UpstreamRequestFilterManagerCallbacks(UpstreamRequest& upstream_request)
      : upstream_request_(upstream_request) {}
  void encodeHeaders(Http::ResponseHeaderMap&, bool end_stream) override {
    upstream_request_.decodeHeaders(std::move(response_headers_), end_stream);
  }
  void encode1xxHeaders(Http::ResponseHeaderMap&) override {
    upstream_request_.decode1xxHeaders(std::move(informational_headers_));
  }
  void encodeData(Buffer::Instance& data, bool end_stream) override {
    upstream_request_.decodeData(data, end_stream);
  }
  void encodeTrailers(Http::ResponseTrailerMap&) override {
    upstream_request_.decodeTrailers(std::move(response_trailers_));
  }
  void encodeMetadata(Http::MetadataMapPtr&& metadata) override {
    upstream_request_.decodeMetadata(std::move(metadata));
  }
  void setRequestTrailers(Http::RequestTrailerMapPtr&& request_trailers) override {
    trailers_ = std::move(request_trailers);
  }
  void setInformationalHeaders(Http::ResponseHeaderMapPtr&& response_headers) override {
    if (informational_headers_ != nullptr) {
      overwritten_headers_.push_back(std::move(informational_headers_));
    }
    informational_headers_ = std::move(response_headers);
  }
  void setResponseHeaders(Http::ResponseHeaderMapPtr&& response_headers) override {
    if (response_headers_ != nullptr) {
      overwritten_headers_.push_back(std::move(response_headers_));
    }
    response_headers_ = std::move(response_headers);
  }
  void setResponseTrailers(Http::ResponseTrailerMapPtr&& response_trailers) override {
    if (response_trailers_ != nullptr) {
      overwritten_headers_.push_back(std::move(response_trailers_));
    }
    response_trailers_ = std::move(response_trailers);
  }
  Http::RequestHeaderMapOptRef requestHeaders() override;
  Http::RequestTrailerMapOptRef requestTrailers() override;
  Http::ResponseHeaderMapOptRef informationalHeaders() override {
    if (informational_headers_) {
      return {*informational_headers_};
    }
    return {};
  }
  Http::ResponseHeaderMapOptRef responseHeaders() override {
    if (response_headers_) {
      return {*response_headers_};
    }
    return {};
  }
  Http::ResponseTrailerMapOptRef responseTrailers() override {
    if (response_trailers_) {
      return {*response_trailers_};
    }
    return {};
  }
  // If the filter manager determines a decoder filter has available, tell
  // the router to resume the flow of data from downstream.
  void onDecoderFilterBelowWriteBufferLowWatermark() override {
    upstream_request_.onBelowWriteBufferLowWatermark();
  }
  // If the filter manager determines a decoder filter has too much data, tell
  // the router to stop the flow of data from downstream.
  void onDecoderFilterAboveWriteBufferHighWatermark() override {
    upstream_request_.onAboveWriteBufferHighWatermark();
  }

  // These functions are delegated to the downstream HCM/FM
  OptRef<const Tracing::Config> tracingConfig() const override;
  const ScopeTrackedObject& scope() override;
  Tracing::Span& activeSpan() override;
  void resetStream(Http::StreamResetReason reset_reason,
                   absl::string_view transport_failure_reason) override;
  OptRef<const Upstream::ClusterInfo> clusterInfo() override;
  Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() override;
  Http::Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() override;

  // Intentional no-op functions.
  void onResponseDataTooLarge() override {}
  void onRequestDataTooLarge() override {}
  void endStream() override {}
  void disarmRequestTimeout() override {}
  void resetIdleTimer() override {}
  // Cancels the upstream pool request or codec stream before the local reply is encoded, so the
  // reply never races a response or callbacks from the released upstream.
  void onLocalReply(Http::Code) override { upstream_request_.resetStream(); }
  void sendGoAwayAndClose(bool graceful [[maybe_unused]] = false) override {}
  // Upgrade filter chains not supported.
  const Router::RouteEntry::UpgradeMap* upgradeMap() override { return nullptr; }

  // Unsupported functions.
  void recreateStream(StreamInfo::FilterStateSharedPtr) override {
    IS_ENVOY_BUG("recreateStream called from upstream HTTP filter");
  }
  OptRef<UpstreamStreamFilterCallbacks> upstreamCallbacks() override { return {*this}; }

  // Http::UpstreamStreamFilterCallbacks
  StreamInfo::StreamInfo& upstreamStreamInfo() override { return upstream_request_.streamInfo(); }
  StreamInfo::StreamInfo& downstreamStreamInfo() override {
    return upstream_request_.downstreamStreamInfo();
  }
  StreamInfo::StreamInfo& localReplyStreamInfo() override {
    return upstream_request_.localReplyStreamInfo();
  }
  OptRef<Http::WebTransportSession> downstreamWebTransportSession() override;
  OptRef<GenericUpstream> upstream() override {
    return makeOptRefFromPtr(upstream_request_.upstream_.get());
  }
  void dumpState(std::ostream& os, int indent_level = 0) const override {
    upstream_request_.dumpState(os, indent_level);
  }
  bool pausedForConnect() const override { return upstream_request_.paused_for_connect_; }
  void setPausedForConnect(bool value) override { upstream_request_.paused_for_connect_ = value; }

  bool pausedForWebsocketUpgrade() const override {
    return upstream_request_.paused_for_websocket_;
  }
  void setPausedForWebsocketUpgrade(bool value) override {
    upstream_request_.paused_for_websocket_ = value;
  }

  bool pausedForGenericUpgrade() const override {
    return upstream_request_.paused_for_generic_upgrade_;
  }
  void setPausedForGenericUpgrade(bool value) override {
    upstream_request_.paused_for_generic_upgrade_ = value;
  }

  void disableRouteTimeoutForWebsocketUpgrade() override;
  void disablePerTryTimeoutForWebsocketUpgrade() override;

  const Http::ConnectionPool::Instance::StreamOptions& upstreamStreamOptions() const override {
    return upstream_request_.upstreamStreamOptions();
  }
  void addUpstreamCallbacks(Http::UpstreamCallbacks& callbacks) override {
    upstream_request_.upstream_callbacks_.push_back(&callbacks);
  }
  void setUpstreamToDownstream(UpstreamToDownstream& upstream_to_downstream_interface) override {
    upstream_request_.upstream_interface_ = upstream_to_downstream_interface;
  }
  bool isHalfCloseEnabled() override { return upstream_request_.enable_half_close_; }
  Http::RequestTrailerMapPtr trailers_;
  Http::ResponseHeaderMapPtr informational_headers_;
  Http::ResponseHeaderMapPtr response_headers_;
  Http::ResponseTrailerMapPtr response_trailers_;
  // Retains headers or trailers superseded by an upstream filter local reply. An encoder filter
  // callback may still reference them on the stack. They share the deferred deletion of the
  // current headers and trailers above.
  std::vector<Http::HeaderMapPtr> overwritten_headers_;
  UpstreamRequest& upstream_request_;
};

} // namespace Router
} // namespace Envoy
