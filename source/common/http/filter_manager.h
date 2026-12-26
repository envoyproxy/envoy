#pragma once

#include <functional>
#include <memory>

#include "envoy/buffer/buffer.h"
#include "envoy/common/optref.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.validate.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/matcher/matcher.h"
#include "envoy/network/socket.h"
#include "envoy/protobuf/message_validator.h"

#include "source/common/buffer/watermark_buffer.h"
#include "source/common/common/dump_state_utils.h"
#include "source/common/common/linked_object.h"
#include "source/common/common/logger.h"
#include "source/common/grpc/common.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/matching/data_impl.h"
#include "source/common/http/utility.h"
#include "source/common/local_reply/local_reply.h"
#include "source/common/matcher/matcher.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "absl/base/attributes.h"
#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Http {

class FilterManager;
class DownstreamFilterManager;

struct ActiveStreamFilterBase;
struct ActiveStreamDecoderFilter;
struct ActiveStreamEncoderFilter;
using ActiveStreamDecoderFilterPtr = std::unique_ptr<ActiveStreamDecoderFilter>;
using ActiveStreamEncoderFilterPtr = std::unique_ptr<ActiveStreamEncoderFilter>;

constexpr absl::string_view LocalReplyFilterStateKey =
    "envoy.filters.network.http_connection_manager.local_reply_owner";
class LocalReplyOwnerObject : public StreamInfo::FilterState::Object {
public:
  // The filter_config_name is expected to outlive the LocalReplyOwnerObject, as it typically
  // comes from the filter configuration.
  LocalReplyOwnerObject(absl::string_view filter_config_name)
      : filter_config_name_(filter_config_name) {}

  absl::string_view filterConfigName() const { return filter_config_name_; }

  ProtobufTypes::MessagePtr serializeAsProto() const override {
    auto message = std::make_unique<Protobuf::StringValue>();
    message->set_value(filter_config_name_);
    return message;
  }

  std::optional<std::string> serializeAsString() const override {
    return std::string(filter_config_name_);
  }

private:
  const absl::string_view filter_config_name_;
};

// Per-filter buffer of the filter manager.
class PerFilterBuffer;

// Applies the stream buffer limit to the total bytes held by all per-filter buffers of one
// direction, with the same hysteresis as Buffer::WatermarkBuffer: the high callback fires once the
// total exceeds the limit, and the low callback fires once it drops back to half the limit.
class PerFilterBufferTracker {
public:
  PerFilterBufferTracker(uint64_t limit, absl::AnyInvocable<void()> above_high_watermark,
                         absl::AnyInvocable<void()> below_low_watermark)
      : above_high_watermark_(std::move(above_high_watermark)),
        below_low_watermark_(std::move(below_low_watermark)) {
    setLimitOnly(limit);
  }

  // Updates the limit, firing any callback triggered by the change.
  void setLimit(uint64_t limit) {
    setLimitOnly(limit);
    check();
  }

  // The filter whose processing is changing the buffers, or nullptr if none. Used as the owner of
  // a local reply sent because the limit was exceeded.
  ActiveStreamFilterBase* activeFilter() const { return active_filter_; }

  // RAII recorder of the active filter, defined in filter_manager.cc.
  class ActiveFilterScope;

private:
  friend class PerFilterBuffer;

  // Accounts for the length change of the buffer since its last report.
  void update(PerFilterBuffer& buffer);
  // Removes the bytes of a destroyed buffer without firing callbacks, as a destroyed
  // WatermarkBuffer does.
  void release(uint64_t length) {
    ASSERT(total_ >= length);
    total_ -= length;
  }
  // Hold the threshold checks while bytes move between two buffers of this tracker, so the
  // source being drained and the destination being filled are seen as one net change.
  void deferChecks() { defer_depth_++; }
  void resumeChecks() {
    defer_depth_--;
    check();
  }
  void setLimitOnly(uint64_t limit) {
    high_watermark_ = limit;
    low_watermark_ = limit / 2;
  }
  void check();

  absl::AnyInvocable<void()> above_high_watermark_;
  absl::AnyInvocable<void()> below_low_watermark_;
  ActiveStreamFilterBase* active_filter_{};
  uint64_t total_{};
  uint64_t high_watermark_{};
  uint64_t low_watermark_{};
  uint32_t defer_depth_{};
  bool above_high_watermark_called_{};
};

// TODO(wbpcode): Rather than allocating every filter with an unique pointer, we could
// construct the filter in place in the vector. This should reduce the heap allocation and
// memory fragmentation.

// HTTP decoder filters. If filters are configured in the following order (assume all three
// filters are both decoder/encoder filters):
//   http_filters:
//     - A
//     - B
//     - C
// The decoder filter chain will iterate through filters A, B, C.
struct StreamDecoderFilters {
  using Element = ActiveStreamDecoderFilter;
  using Iterator = std::vector<ActiveStreamDecoderFilterPtr>::iterator;

  Iterator begin() { return entries_.begin(); }
  Iterator end() { return entries_.end(); }

  std::vector<ActiveStreamDecoderFilterPtr> entries_;
};

// HTTP encoder filters. If filters are configured in the following order (assume all three
// filters are both decoder/encoder filters):
//   http_filters:
//     - A
//     - B
//     - C
// Unlike the decoder filter, the encoder filter chain will iterate with the
// reverse order of the configured filters, i.e., C, B, A. This is why we use reverse_iterator
// here.
struct StreamEncoderFilters {
  using Element = ActiveStreamEncoderFilter;
  using Iterator = std::vector<ActiveStreamEncoderFilterPtr>::reverse_iterator;

  Iterator begin() { return entries_.rbegin(); }
  Iterator end() { return entries_.rend(); }

  std::vector<ActiveStreamEncoderFilterPtr> entries_;
};

/**
 * Base class wrapper for both stream encoder and decoder filters.
 *
 * This class is responsible for performing matching and updating match data when a match tree is
 * configured for the associated filter. When not using a match tree, only minimal overhead (i.e.
 * memory overhead of unused fields) should apply.
 */
struct ActiveStreamFilterBase : public virtual StreamFilterCallbacks,
                                Logger::Loggable<Logger::Id::http> {
  ActiveStreamFilterBase(FilterManager& parent, absl::string_view filter_config_name)
      : parent_(parent), iteration_state_(IterationState::Continue),
        filter_context_(filter_config_name) {}

  // Functions in the following block are called after the filter finishes processing
  // corresponding data. Those functions handle state updates and data storage (if needed)
  // according to the status returned by filter's callback functions.
  bool commonHandleAfter1xxHeadersCallback(Filter1xxHeadersStatus status);
  bool commonHandleAfterHeadersCallback(FilterHeadersStatus status, bool& end_stream);
  bool commonHandleAfterDataCallback(FilterDataStatus status, Buffer::Instance& provided_data,
                                     bool& buffer_was_streaming,
                                     bool provided_data_nonempty_before_callback);
  bool commonHandleAfterTrailersCallback(FilterTrailersStatus status);

  // Buffers provided_data.
  void commonHandleBufferData(Buffer::Instance& provided_data);

  // If iteration has stopped for all frame types, calls this function to buffer the data before
  // the filter processes data. The function also updates streaming state.
  void commonBufferDataIfStopAll(Buffer::Instance& provided_data, bool& buffer_was_streaming);

  void commonContinue();
  virtual bool canContinue() PURE;
  virtual Buffer::InstancePtr createBuffer() PURE;
  // Buffer that body data stopped at this filter is buffered into, and that
  // decodingBuffer()/encodingBuffer(), addDecodedData()/addEncodedData() and
  // modifyDecodingBuffer()/modifyEncodingBuffer() operate on. This is the stream-level buffer
  // shared by all filters. With per-filter buffer enabled, it is the filter's own buffer, which
  // only holds the data stopped at this filter, so a filter never sees, changes or replays the
  // data held by other filters.
  virtual Buffer::InstancePtr& bufferedData() PURE;
  // Whether the end of the stream has been observed, used for the end_stream flag when resuming
  // iteration. With per-filter observed end stream enabled, this is whether the end-of-stream
  // marker has reached this filter's position: an end-stream-carrying frame was either delivered
  // to this filter or parked at this position while iteration is stopped. Otherwise it is the
  // stream-level observed_[de|en]code_end_stream_ flag.
  bool observedEndStream() const;
  // Whether the filter manager has observed the end of the stream in this direction, no matter
  // which filter positions the end-of-stream marker has reached.
  virtual bool streamObservedEndStream() const PURE;
  // Whether a filter before this one, in the iteration order of this direction, holds the end of
  // the stream (see holds_end_stream_), so that it is not this filter's to send on when it resumes
  // iteration. Always false once the end of the stream has been delivered to this filter, with
  // per-filter buffer enabled, where observedEndStream() already tells whether the end of the
  // stream has reached this filter, and when the runtime guard
  // envoy.reloadable_features.filter_manager_continue_without_held_end_stream is disabled.
  bool endStreamHeldByEarlierFilter() const;
  // Whether any filter before this one, in the iteration order of this direction, has
  // holds_end_stream_ set.
  virtual bool earlierFilterHoldsEndStream() const PURE;
  virtual bool has1xxHeaders() PURE;
  virtual void do1xxHeaders() PURE;
  virtual void doHeaders(bool end_stream) PURE;
  virtual void doData(bool end_stream) PURE;
  // Continues the trailers of this direction. With held trailers forwarding, they are forwarded
  // from the filter holding them, if any. See FilterManager::TrailersState.
  virtual void doTrailers() PURE;
  virtual bool hasTrailers() PURE;
  virtual void doMetadata() PURE;
  // TODO(soya3129): make this pure when adding impl to encoder filter.
  virtual void handleMetadataAfterHeadersCallback() PURE;

  // Http::StreamFilterCallbacks
  OptRef<const Network::Connection> connection() override;
  Event::Dispatcher& dispatcher() override;
  OptRef<const Router::Route> route() override;
  Router::RouteConstSharedPtr routeSharedPtr() override;
  void resetStream(Http::StreamResetReason reset_reason,
                   absl::string_view transport_failure_reason) override;
  OptRef<const Upstream::ClusterInfo> clusterInfo() override;
  Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() override;
  uint64_t streamId() const override;
  StreamInfo::StreamInfo& streamInfo() override;
  Tracing::Span& activeSpan() override;
  OptRef<const Tracing::Config> tracingConfig() const override;
  const ScopeTrackedObject& scope() override;
  void restoreContextOnContinue(ScopeTrackedObjectStack& tracked_object_stack) override;
  void resetIdleTimer() override;
  const Router::RouteSpecificFilterConfig* mostSpecificPerFilterConfig() const override;
  Router::RouteSpecificFilterConfigs perFilterConfigs() const override;
  Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() override;
  OptRef<DownstreamStreamFilterCallbacks> downstreamCallbacks() override;
  OptRef<UpstreamStreamFilterCallbacks> upstreamCallbacks() override;
  absl::string_view filterConfigName() const override { return filter_context_.config_name; }
  RequestHeaderMapOptRef requestHeaders() override;
  RequestTrailerMapOptRef requestTrailers() override;
  ResponseHeaderMapOptRef informationalHeaders() override;
  ResponseHeaderMapOptRef responseHeaders() override;
  ResponseTrailerMapOptRef responseTrailers() override;
  void setBufferLimit(uint64_t limit) override;
  uint64_t bufferLimit() override;

  // Functions to set or get iteration state.
  bool canIterate() { return iteration_state_ == IterationState::Continue; }
  bool stoppedAll() {
    return iteration_state_ == IterationState::StopAllBuffer ||
           iteration_state_ == IterationState::StopAllWatermark;
  }
  void allowIteration() {
    ASSERT(iteration_state_ != IterationState::Continue);
    iteration_state_ = IterationState::Continue;
  }
  MetadataMapVector* getSavedRequestMetadata() {
    if (saved_request_metadata_ == nullptr) {
      saved_request_metadata_ = std::make_unique<MetadataMapVector>();
    }
    return saved_request_metadata_.get();
  }
  MetadataMapVector* getSavedResponseMetadata() {
    if (saved_response_metadata_ == nullptr) {
      saved_response_metadata_ = std::make_unique<MetadataMapVector>();
    }
    return saved_response_metadata_.get();
  }

  Router::RouteConstSharedPtr getRouteSharedPtr() const;
  OptRef<const Router::Route> getRoute() const;

  void sendLocalReply(Code code, absl::string_view body,
                      std::function<void(ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details);

  // A vector to save metadata when the current filter's [de|en]codeMetadata() can not be called,
  // either because [de|en]codeHeaders() of the current filter returns StopAllIteration or because
  // [de|en]codeHeaders() adds new metadata to [de|en]code, but we don't know
  // [de|en]codeHeaders()'s return value yet. The storage is created on demand.
  std::unique_ptr<MetadataMapVector> saved_request_metadata_{nullptr};
  std::unique_ptr<MetadataMapVector> saved_response_metadata_{nullptr};
  // The state of iteration.
  enum class IterationState : uint8_t {
    Continue,            // Iteration has not stopped for any frame type.
    StopSingleIteration, // Iteration has stopped for headers, 100-continue, or data.
    StopAllBuffer,       // Iteration has stopped for all frame types, and following data should
                         // be buffered.
    StopAllWatermark,    // Iteration has stopped for all frame types, and following data should
                         // be buffered until high watermark is reached.
  };
  FilterManager& parent_;
  IterationState iteration_state_{};

  const FilterContext filter_context_;

  // Created on demand and only used with per-filter buffer enabled. See bufferedData().
  // TODO(wbpcode): add new filter callback methods that take advantage of the per-filter buffer
  // (e.g. access to the replayed frame and to the filter's own buffer separately), so filters
  // do not need to rely on the legacy decodingBuffer()/addDecodedData() semantics.
  Buffer::InstancePtr buffered_data_;

  // If the filter resumes iteration from a StopAllBuffer/Watermark state, the current filter
  // hasn't parsed data and trailers. As a result, the filter iteration should start with the
  // current filter instead of the next one. If true, filter iteration starts with the current
  // filter. Otherwise, starts with the next filter in the chain.
  bool iterate_from_current_filter_{};
  bool headers_continued_{};
  bool continued_1xx_headers_{};
  // If true, end_stream is called for this filter.
  bool end_stream_{};
  // If true, the filter has processed headers.
  bool processed_headers_{};
  // True once the end-of-stream marker has reached this filter's position. Unlike end_stream_,
  // which is set only when the terminal frame is actually delivered to the filter's callback,
  // this is also set when that frame parks at this position without the filter being invoked.
  // Frame deliveries latch this flag (|=) and never clear it; only the data injection APIs,
  // which author the marker rather than record its arrival, may retract it.
  bool observed_end_stream_{};
  // True while this filter holds the end of the stream: it returned StopIterationNoBuffer for the
  // data frame that ended the stream, so the frame was neither sent on nor left in the filter
  // manager's buffer, and the filter has not yet resumed iteration or injected the end of the
  // stream itself. Until it does, a later filter that resumes iteration (e.g. one that stopped
  // the headers this filter had already sent on) must not end the stream: the body the holding
  // filter sends on afterwards would be dropped. The state is kept per filter, not per stream, so
  // that it is evaluated relative to the position of the resuming filter and goes away with the
  // filter. Unlike observed_end_stream_, it is maintained and read without per-filter buffer.
  bool holds_end_stream_{};
  // True once this filter has injected the end of the stream itself. If it did so from inside the
  // callback for the frame that ended the stream, it does not hold the end of the stream when that
  // callback returns StopIterationNoBuffer.
  bool end_stream_injected_{};
};

/**
 * Wrapper for a stream decoder filter.
 */
struct ActiveStreamDecoderFilter : public ActiveStreamFilterBase,
                                   public StreamDecoderFilterCallbacks {
  ActiveStreamDecoderFilter(FilterManager& parent, StreamDecoderFilterSharedPtr filter,
                            absl::string_view filter_config_name)
      : ActiveStreamFilterBase(parent, filter_config_name), handle_(std::move(filter)) {
    handle_->setDecoderFilterCallbacks(*this);
  }

  // ActiveStreamFilterBase
  bool canContinue() override;
  Buffer::InstancePtr createBuffer() override;
  Buffer::InstancePtr& bufferedData() override;
  bool streamObservedEndStream() const override;
  bool earlierFilterHoldsEndStream() const override;
  bool has1xxHeaders() override { return false; }
  void do1xxHeaders() override { IS_ENVOY_BUG("unexpected 1xx headers"); }
  void doHeaders(bool end_stream) override;
  void doData(bool end_stream) override;
  void doMetadata() override {
    if (saved_request_metadata_ != nullptr) {
      drainSavedRequestMetadata();
    }
  }
  void doTrailers() override;
  bool hasTrailers() override;

  void drainSavedRequestMetadata();
  // This function is called after the filter calls decodeHeaders() to drain accumulated metadata.
  void handleMetadataAfterHeadersCallback() override;

  // Http::StreamDecoderFilterCallbacks
  OptRef<WebTransportSession> webTransportSession() override;
  void addDecodedData(Buffer::Instance& data, bool streaming) override;
  void injectDecodedDataToFilterChain(Buffer::Instance& data, bool end_stream) override;
  void injectDecodedHeadersToFilterChain(bool end_stream) override;
  RequestTrailerMap& addDecodedTrailers() override;
  MetadataMapVector& addDecodedMetadata() override;
  void continueDecoding() override;
  const Buffer::Instance* decodingBuffer() override;

  void modifyDecodingBuffer(std::function<void(Buffer::Instance&)> callback) override;

  void sendLocalReply(Code code, absl::string_view body,
                      std::function<void(ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details) override;
  void encode1xxHeaders(ResponseHeaderMapPtr&& headers) override;
  void encodeHeaders(ResponseHeaderMapPtr&& headers, bool end_stream,
                     absl::string_view details) override;
  void encodeData(Buffer::Instance& data, bool end_stream) override;
  void encodeTrailers(ResponseTrailerMapPtr&& trailers) override;
  void encodeMetadata(MetadataMapPtr&& metadata_map_ptr) override;
  void onDecoderFilterAboveWriteBufferHighWatermark() override;
  void onDecoderFilterBelowWriteBufferLowWatermark() override;
  void addDownstreamWatermarkCallbacks(DownstreamWatermarkCallbacks& watermark_callbacks) override;
  void
  removeDownstreamWatermarkCallbacks(DownstreamWatermarkCallbacks& watermark_callbacks) override;
  void addSidestreamWatermarkCallbacks(DownstreamWatermarkCallbacks& watermark_callbacks) override;
  void
  removeSidestreamWatermarkCallbacks(DownstreamWatermarkCallbacks& watermark_callbacks) override;
  bool downstreamAboveHighWatermark() const override;
  void addUpstreamWatermarkCallbacks(UpstreamWatermarkCallbacks& watermark_callbacks) override;
  void removeUpstreamWatermarkCallbacks(UpstreamWatermarkCallbacks& watermark_callbacks) override;
  bool recreateStream(const Http::ResponseHeaderMap* original_response_headers) override;

  void addUpstreamSocketOptions(const Network::Socket::OptionsSharedPtr& options) override;

  Network::Socket::OptionsSharedPtr getUpstreamSocketOptions() const override;
  Buffer::BufferMemoryAccountSharedPtr account() const override;
  void setUpstreamOverrideHost(Upstream::LoadBalancerContext::OverrideHost) override;
  OptRef<const Upstream::LoadBalancerContext::OverrideHost> upstreamOverrideHost() const override;
  bool shouldLoadShed() const override;
  void sendGoAwayAndClose(bool graceful = false) override;

  // Each decoder filter instance checks if the request passed to the filter is gRPC
  // so that we can issue gRPC local responses to gRPC requests. Filter's decodeHeaders()
  // called here may change the content type, so we must check it before the call.
  FilterHeadersStatus decodeHeaders(RequestHeaderMap& headers, bool end_stream) {
    is_grpc_request_ = Grpc::Common::isGrpcRequestHeaders(headers);
    FilterHeadersStatus status = handle_->decodeHeaders(headers, end_stream);
    return status;
  }

  // Encoding end_stream by a non-terminal filters (i.e. cache filter) always causes the decoding to
  // be stopped even if independent half-close is enabled. For simplicity, independent half-close is
  // enabled only when the terminal filter is encoding the response.
  void stopDecodingIfNonTerminalFilterEncodedEndStream(bool encoded_end_stream);
  StreamDecoderFilters::Iterator entry() const { return entry_; }

  StreamDecoderFilterSharedPtr handle_;
  StreamDecoderFilters::Iterator entry_;
  bool is_grpc_request_{};
};

/**
 * Wrapper for a stream encoder filter.
 */
struct ActiveStreamEncoderFilter : public ActiveStreamFilterBase,
                                   public StreamEncoderFilterCallbacks {
  ActiveStreamEncoderFilter(FilterManager& parent, StreamEncoderFilterSharedPtr filter,
                            absl::string_view filter_config_name)
      : ActiveStreamFilterBase(parent, filter_config_name), handle_(std::move(filter)) {
    handle_->setEncoderFilterCallbacks(*this);
  }

  // ActiveStreamFilterBase
  bool canContinue() override;
  Buffer::InstancePtr createBuffer() override;
  Buffer::InstancePtr& bufferedData() override;
  bool streamObservedEndStream() const override;
  bool earlierFilterHoldsEndStream() const override;
  bool has1xxHeaders() override;
  void do1xxHeaders() override;
  void doHeaders(bool end_stream) override;
  void doData(bool end_stream) override;
  void drainSavedResponseMetadata();
  void handleMetadataAfterHeadersCallback() override;

  void doMetadata() override {
    if (saved_response_metadata_ != nullptr) {
      drainSavedResponseMetadata();
    }
  }
  void doTrailers() override;
  bool hasTrailers() override;

  // Http::StreamEncoderFilterCallbacks
  void addEncodedData(Buffer::Instance& data, bool streaming) override;
  void injectEncodedDataToFilterChain(Buffer::Instance& data, bool end_stream) override;
  void injectEncodedHeadersToFilterChain(bool end_stream) override;
  ResponseTrailerMap& addEncodedTrailers() override;
  void addEncodedMetadata(MetadataMapPtr&& metadata_map) override;
  void onEncoderFilterAboveWriteBufferHighWatermark() override;
  void onEncoderFilterBelowWriteBufferLowWatermark() override;
  void continueEncoding() override;
  const Buffer::Instance* encodingBuffer() override;
  void modifyEncodingBuffer(std::function<void(Buffer::Instance&)> callback) override;
  void sendLocalReply(Code code, absl::string_view body,
                      std::function<void(ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details) override;

  StreamEncoderFilters::Iterator entry() const { return entry_; }

  StreamEncoderFilterSharedPtr handle_;
  StreamEncoderFilters::Iterator entry_;
};

/**
 * Callbacks invoked by the FilterManager to pass filter data/events back to the caller.
 */
class FilterManagerCallbacks {
public:
  virtual ~FilterManagerCallbacks() = default;

  /**
   * @return the WebTransport session of the codec stream this filter manager is bound to, if any.
   * The downstream HTTP connection manager returns the downstream codec stream's session; the
   * default empty OptRef applies elsewhere.
   */
  virtual OptRef<WebTransportSession> webTransportSession() { return {}; }

  /**
   * Called when the provided headers have been encoded by all the filters in the chain.
   * @param response_headers the encoded headers.
   * @param end_stream whether this is a header only response.
   */
  virtual void encodeHeaders(ResponseHeaderMap& response_headers, bool end_stream) PURE;

  /**
   * Called when the provided 100 Continue headers have been encoded by all the filters in the
   * chain.
   * @param response_headers the encoded headers.
   */
  virtual void encode1xxHeaders(ResponseHeaderMap& response_headers) PURE;

  /**
   * Called when the provided data has been encoded by all filters in the chain.
   * @param data the encoded data.
   * @param end_stream whether this is the end of the response.
   */
  virtual void encodeData(Buffer::Instance& data, bool end_stream) PURE;

  /**
   * Called when the provided trailers have been encoded by all filters in the chain.
   * @param trailers the encoded trailers.
   */
  virtual void encodeTrailers(ResponseTrailerMap& trailers) PURE;

  /**
   * Called when the provided metadata has been encoded by all filters in the chain.
   * @param trailers the encoded trailers.
   */
  virtual void encodeMetadata(MetadataMapPtr&& metadata) PURE;

  /**
   * Injects request trailers into a stream that originally did not have request trailers.
   */
  virtual void setRequestTrailers(RequestTrailerMapPtr&& request_trailers) PURE;

  /**
   * Passes ownership of received informational headers to the parent. This may be called multiple
   * times in the case of multiple upstream calls.
   */
  virtual void setInformationalHeaders(ResponseHeaderMapPtr&& response_headers) PURE;

  /**
   * Passes ownership of received response headers to the parent. This may be called multiple times
   * in the case of multiple upstream calls.
   */
  virtual void setResponseHeaders(ResponseHeaderMapPtr&& response_headers) PURE;

  /**
   * Passes ownership of received response trailers to the parent. This may be called multiple times
   * in the case of multiple upstream calls.
   */
  virtual void setResponseTrailers(ResponseTrailerMapPtr&& response_trailers) PURE;

  /**
   * Optionally updates response code stats based on the details in the headers.
   */
  virtual void chargeStats(const ResponseHeaderMap& /*headers*/) {}

  // TODO(snowp): We should consider moving filter access to headers/trailers to happen via the
  // callbacks instead of via the encode/decode callbacks on the filters.

  /**
   * The downstream request headers if set.
   */
  virtual RequestHeaderMapOptRef requestHeaders() PURE;

  /**
   * The downstream request trailers if present.
   */
  virtual RequestTrailerMapOptRef requestTrailers() PURE;

  /**
   * Retrieves a pointer to the continue headers set via the call to setInformationalHeaders.
   */
  virtual ResponseHeaderMapOptRef informationalHeaders() PURE;

  /**
   * Retrieves a pointer to the response headers set via the last call to setResponseHeaders.
   * Note that response headers might be set multiple times (e.g. if a local reply is issued after
   * headers have been received but before headers have been encoded), so it is not safe in general
   * to assume that any set of headers will be valid for the duration of a stream.
   */
  virtual ResponseHeaderMapOptRef responseHeaders() PURE;

  /**
   * Retrieves a pointer to the last response trailers set via setResponseTrailers.
   * Note that response trailers might be set multiple times, so it is not safe in general to assume
   * that any set of trailers will be valid for the duration of the stream.
   */
  virtual ResponseTrailerMapOptRef responseTrailers() PURE;

  /**
   * Called after encoding has completed.
   */
  virtual void endStream() PURE;

  /**
   * Attempt to send GOAWAY and close the connection.
   */
  virtual void sendGoAwayAndClose(bool graceful = false) PURE;

  /**
   * Called when the stream write buffer is no longer above the low watermark.
   */
  virtual void onDecoderFilterBelowWriteBufferLowWatermark() PURE;

  /**
   * Called when the stream write buffer is above above the high watermark.
   */
  virtual void onDecoderFilterAboveWriteBufferHighWatermark() PURE;

  /**
   * Called when request activity indicates that the request timeout should be disarmed.
   */
  virtual void disarmRequestTimeout() PURE;

  /**
   * Called when stream activity indicates that the stream idle timeout should be reset.
   */
  virtual void resetIdleTimer() PURE;

  /**
   * Called when the stream should be re-created, e.g. for an internal redirect.
   */
  virtual void recreateStream(StreamInfo::FilterStateSharedPtr filter_state) PURE;

  /**
   * Called when the stream should be reset.
   */
  virtual void
  resetStream(Http::StreamResetReason reset_reason = Http::StreamResetReason::LocalReset,
              absl::string_view transport_failure_reason = "") PURE;

  /**
   * Returns the upgrade map for the current route entry.
   */
  virtual const Router::RouteEntry::UpgradeMap* upgradeMap() PURE;

  /**
   * Returns the cluster info for the current route entry.
   */
  virtual OptRef<const Upstream::ClusterInfo> clusterInfo() PURE;

  /**
   * @return ClusterInfoConstSharedPtr the cluster info for the current route entry, extended to
   * allow a caller to extend or transfer ownership.
   */
  virtual Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() PURE;

  /**
   * Returns the current active span.
   */
  virtual Tracing::Span& activeSpan() PURE;

  // TODO(snowp): It might make more sense to pass (optional?) counters to the FM instead of
  // calling back out to the AS to record them.
  /**
   * Called when a stream fails due to the response data being too large.
   */
  virtual void onResponseDataTooLarge() PURE;

  /**
   * Called when a stream fails due to the request data being too large.
   */
  virtual void onRequestDataTooLarge() PURE;

  /**
   * Returns the Http1StreamEncoderOptions associated with the response encoder.
   */
  virtual Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() PURE;

  /**
   * Returns the UpstreamStreamFilterCallbacks for upstream HTTP filters.
   */
  virtual OptRef<UpstreamStreamFilterCallbacks> upstreamCallbacks() { return {}; }

  /**
   * Called when a local reply is made by the filter manager.
   * @param code the response code of the local reply.
   */
  virtual void onLocalReply(Code code) PURE;

  /**
   * Returns the tracing configuration to use for this stream.
   */
  virtual OptRef<const Tracing::Config> tracingConfig() const PURE;

  /**
   * Returns the tracked scope to use for this stream.
   */
  virtual const ScopeTrackedObject& scope() PURE;

  /**
   * Returns the DownstreamStreamFilterCallbacks for downstream HTTP filters.
   */
  virtual OptRef<DownstreamStreamFilterCallbacks> downstreamCallbacks() { return {}; }
  /**
   * Returns if close from the upstream is to be handled with half-close semantics.
   * This is used for HTTP/1.1 codec.
   */
  virtual bool isHalfCloseEnabled() PURE;
};

/**
 * This class allows the remote address to be overridden for HTTP stream info. This is used for
 * XFF handling. This is required to avoid providing stream info with a non-const connection info
 * provider. Private inheritance from ConnectionInfoProvider is used to make sure users get the
 * address provider via the normal getter.
 */
class OverridableRemoteConnectionInfoSetterStreamInfo : public StreamInfo::StreamInfoImpl,
                                                        private Network::ConnectionInfoProvider {
public:
  using StreamInfoImpl::StreamInfoImpl;

  void setDownstreamRemoteAddress(
      const Network::Address::InstanceConstSharedPtr& downstream_remote_address) {
    // TODO(rgs1): we should assert overridden_downstream_remote_address_ is nullptr,
    // but we are currently relaxing this as a workaround to:
    //
    // https://github.com/envoyproxy/envoy/pull/14432#issuecomment-758167614
    overridden_downstream_remote_address_ = downstream_remote_address;
  }

  // StreamInfo::StreamInfo
  const Network::ConnectionInfoProvider& downstreamAddressProvider() const override {
    return *this;
  }

  // Network::ConnectionInfoProvider
  const Network::Address::InstanceConstSharedPtr& localAddress() const override {
    return StreamInfoImpl::downstreamAddressProvider().localAddress();
  }
  const Network::Address::InstanceConstSharedPtr& directLocalAddress() const override {
    return StreamInfoImpl::downstreamAddressProvider().directLocalAddress();
  }
  bool localAddressRestored() const override {
    return StreamInfoImpl::downstreamAddressProvider().localAddressRestored();
  }
  const Network::Address::InstanceConstSharedPtr& remoteAddress() const override {
    return overridden_downstream_remote_address_ != nullptr
               ? overridden_downstream_remote_address_
               : StreamInfoImpl::downstreamAddressProvider().remoteAddress();
  }
  const Network::Address::InstanceConstSharedPtr& directRemoteAddress() const override {
    return StreamInfoImpl::downstreamAddressProvider().directRemoteAddress();
  }
  absl::string_view requestedServerName() const override {
    return StreamInfoImpl::downstreamAddressProvider().requestedServerName();
  }
  const std::vector<std::string>& requestedApplicationProtocols() const override {
    return StreamInfoImpl::downstreamAddressProvider().requestedApplicationProtocols();
  }
  std::optional<uint64_t> connectionID() const override {
    return StreamInfoImpl::downstreamAddressProvider().connectionID();
  }
  std::optional<absl::string_view> interfaceName() const override {
    return StreamInfoImpl::downstreamAddressProvider().interfaceName();
  }
  Ssl::ConnectionInfoConstSharedPtr sslConnection() const override {
    return StreamInfoImpl::downstreamAddressProvider().sslConnection();
  }
  void dumpState(std::ostream& os, int indent_level) const override {
    StreamInfoImpl::dumpState(os, indent_level);

    const char* spaces = spacesForLevel(indent_level);
    os << spaces << "OverridableRemoteConnectionInfoSetterStreamInfo " << this
       << DUMP_MEMBER_AS(remoteAddress(), remoteAddress()->asStringView())
       << DUMP_MEMBER_AS(directRemoteAddress(), directRemoteAddress()->asStringView())
       << DUMP_MEMBER_AS(localAddress(), localAddress()->asStringView()) << "\n";
  }
  absl::string_view ja3Hash() const override {
    return StreamInfoImpl::downstreamAddressProvider().ja3Hash();
  }
  absl::string_view ja4Hash() const override {
    return StreamInfoImpl::downstreamAddressProvider().ja4Hash();
  }
  const std::optional<std::chrono::milliseconds>& roundTripTime() const override {
    return StreamInfoImpl::downstreamAddressProvider().roundTripTime();
  }
  OptRef<const Network::FilterChainInfo> filterChainInfo() const override {
    return StreamInfoImpl::downstreamAddressProvider().filterChainInfo();
  }
  OptRef<const Network::ListenerInfo> listenerInfo() const override {
    return StreamInfoImpl::downstreamAddressProvider().listenerInfo();
  }

private:
  Network::Address::InstanceConstSharedPtr overridden_downstream_remote_address_;
};

/**
 * FilterManager manages decoding a request through a series of decoding filter and the encoding
 * of the resulting response.
 */
class FilterManager : public ScopeTrackedObject, Logger::Loggable<Logger::Id::http> {
public:
  FilterManager(FilterManagerCallbacks& filter_manager_callbacks, Event::Dispatcher& dispatcher,
                OptRef<const Network::Connection> connection, uint64_t stream_id,
                Buffer::BufferMemoryAccountSharedPtr account, bool proxy_100_continue,
                uint64_t buffer_limit)
      : filter_manager_callbacks_(filter_manager_callbacks), dispatcher_(dispatcher),
        connection_(connection), stream_id_(stream_id), account_(std::move(account)),
        proxy_100_continue_(proxy_100_continue),
        per_filter_buffer_(ENVOY_RUNTIME_FEATURE_ENABLED(
            "envoy.reloadable_features.filter_manager_per_filter_buffer")),
        inject_data_with_state_update_(ENVOY_RUNTIME_FEATURE_ENABLED(
            "envoy.reloadable_features.ext_proc_inject_data_with_state_update")),
        request_buffer_tracker_(
            buffer_limit,
            [this]() -> void { requestDataTooLarge(request_buffer_tracker_.activeFilter()); },
            [this]() -> void { requestDataDrained(); }),
        response_buffer_tracker_(
            buffer_limit,
            [this]() -> void { responseDataTooLarge(response_buffer_tracker_.activeFilter()); },
            [this]() -> void { responseDataDrained(); }),
        forward_held_trailers_(Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.filter_manager_forward_held_trailers")),
        grpc_local_reply_requires_post_(Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.grpc_local_reply_requires_post")),
        buffer_limit_(buffer_limit) {}

  ~FilterManager() override {
    ASSERT(state_.destroyed_);
    ASSERT(state_.filter_call_state_ == 0);
    ASSERT(state_.defer_local_reply_depth_ == 0);
    ASSERT(prepared_local_reply_ == nullptr,
           "Filter Manager destroyed without executing prepared local reply");
  }

  // Returns the WebTransport session of the codec stream this filter manager is bound to, if any.
  // Delegates to the FilterManagerCallbacks (e.g. the HTTP connection manager's ActiveStream).
  OptRef<WebTransportSession> webTransportSession() {
    return filter_manager_callbacks_.webTransportSession();
  }

  // ScopeTrackedObject
  OptRef<const StreamInfo::StreamInfo> trackedStream() const override { return streamInfo(); }
  void dumpState(std::ostream& os, int indent_level = 0) const override {
    const char* spaces = spacesForLevel(indent_level);
    os << spaces << "FilterManager " << this << DUMP_MEMBER(state_.has_1xx_headers_)
       << DUMP_MEMBER(state_.decoder_filter_chain_complete_)
       << DUMP_MEMBER(state_.encoder_filter_chain_complete_)
       << DUMP_MEMBER(state_.observed_decode_end_stream_)
       << DUMP_MEMBER(state_.decoder_injection_pending_)
       << DUMP_MEMBER(state_.observed_encode_end_stream_) << "\n";

    DUMP_DETAILS(filter_manager_callbacks_.requestHeaders());
    DUMP_DETAILS(filter_manager_callbacks_.requestTrailers());
    DUMP_DETAILS(filter_manager_callbacks_.responseHeaders());
    DUMP_DETAILS(filter_manager_callbacks_.responseTrailers());
    DUMP_DETAILS(&streamInfo());
  }

  void log(const Formatter::Context log_context) {
    for (const auto& log_handler : access_log_handlers_) {
      log_handler->log(log_context, streamInfo());
    }
  }

  const AccessLog::InstanceSharedPtrVector& accessLogHandlers() { return access_log_handlers_; }

  void onStreamComplete() {
    for (auto filter : filters_) {
      filter->onStreamComplete();
    }
  }

  void destroyFilters() {
    state_.destroyed_ = true;

    for (auto filter : filters_) {
      filter->onDestroy();
    }
  }

  /**
   * Decodes the provided headers starting at the first filter in the chain.
   * @param headers the headers to decode.
   * @param end_stream whether the request is header only.
   */
  void decodeHeaders(RequestHeaderMap& headers, bool end_stream) {
    state_.observed_decode_end_stream_ = end_stream;
    decodeHeaders(nullptr, headers, end_stream);
  }

  /**
   * Decodes the provided data starting at the first filter in the chain.
   * @param data the data to decode.
   * @param end_stream whether this data is the end of the request.
   */
  void decodeData(Buffer::Instance& data, bool end_stream) {
    state_.observed_decode_end_stream_ = end_stream;
    if (end_stream) {
      // The client's end of stream overrides an earlier injection, as it does for the stream-level
      // flag when that flag is rewritten by injection.
      state_.decoder_injection_pending_ = false;
    }
    decodeData(nullptr, data, end_stream, FilterIterationStartState::CanStartFromCurrent);
  }

  /**
   * Decodes the provided trailers starting at the first filter in the chain.
   * @param trailers the trailers to decode.
   */
  void decodeTrailers(RequestTrailerMap& trailers) {
    state_.observed_decode_end_stream_ = true;
    // See decodeData() above.
    state_.decoder_injection_pending_ = false;
    decodeTrailers(nullptr, trailers);
  }

  /**
   * Decodes the provided metadata starting at the first filter in the chain.
   * @param metadata_map the metadata to decode.
   */
  void decodeMetadata(MetadataMap& metadata_map) { decodeMetadata(nullptr, metadata_map); }

  void disarmRequestTimeout();

  /**
   * If end_stream is true, marks encoding as complete. This is a noop if end_stream is false.
   * @param end_stream whether encoding is complete.
   */
  void maybeEndEncode(bool end_stream);

  /**
   * If terminal_filter_decoded_end_stream is true, marks decoding as complete. This is a noop if
   * terminal_filter_decoded_end_stream is false.
   * @param end_stream whether decoding is complete.
   */
  void maybeEndDecode(bool terminal_filter_decoded_end_stream);

  void checkAndCloseStreamIfFullyClosed();

  virtual void sendLocalReply(Code code, absl::string_view body,
                              const std::function<void(ResponseHeaderMap& headers)>& modify_headers,
                              const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                              absl::string_view details);

  void resetStream(StreamResetReason reason, absl::string_view transport_failure_reason);

  // Possibly increases buffer_limit_ to the value of limit.
  void setBufferLimit(uint64_t limit);

  /**
   * @return uint64_t the current buffer limit.
   */
  uint64_t bufferLimit() const { return buffer_limit_; }

  /**
   * @return bool whether any above high watermark triggers are currently active
   */
  bool aboveHighWatermark() const { return watermark_callbacks_.depth() != 0; }
  bool downstreamAboveHighWatermark() const { return sidestream_watermark_callbacks_.depth() != 0; }

  // Pass on downstream watermark callbacks to watermark subscribers (e.g. the router filter and
  // side-streams on the downstream filter manager, or UpstreamCodecFilter and subscribed upstream
  // filters on an UpstreamFilterManager).
  void callHighWatermarkCallbacks();
  void callLowWatermarkCallbacks();

  // Pass on encoder filter watermark callbacks to downstream watermark subscribers (excluding
  // side-streams).
  void callEncoderFilterHighWatermarkCallbacks();
  void callEncoderFilterLowWatermarkCallbacks();

  // Pass on upstream-request watermark callbacks to subscribers. These are driven by the aggregate
  // back-pressure raised toward the request source via onDecoderFilterAboveWriteBufferHighWatermark
  // (notably by the router's UpstreamRequest), and let a filter that produces request data of its
  // own pause/resume in step with the upstream.
  void callUpstreamHighWatermarkCallbacks();
  void callUpstreamLowWatermarkCallbacks();
  uint32_t upstreamHighWatermarkCount() const { return upstream_watermark_callbacks_.depth(); }

  void requestHeadersInitialized() {
    const RequestHeaderMap& headers = filter_manager_callbacks_.requestHeaders().ref();
    if (Http::Headers::get().MethodValues.Head == headers.getMethodValue()) {
      state_.is_head_request_ = true;
    }
    // Only a POST request can be a gRPC request. A GET or HEAD request that carries a gRPC
    // content type gets an ordinary HTTP local reply instead of a trailers-only 200 that an HTTP
    // cache could store (https://github.com/envoyproxy/envoy/issues/48070).
    state_.is_grpc_request_ = grpc_local_reply_requires_post_
                                  ? Grpc::Common::isGrpcPostRequestHeaders(headers)
                                  : Grpc::Common::isGrpcRequestHeaders(headers);
  }

  /**
   * Marks local processing as complete.
   * TODO(yanvlasov): deprecate and decommission this function.
   */
  void setLocalComplete() {
    state_.observed_encode_end_stream_ = true;
    state_.decoder_filter_chain_aborted_ = true;
  }

  /**
   * Whether the filters have been destroyed.
   */
  bool destroyed() const { return state_.destroyed_; }

  /**
   * Whether remote processing has been marked as complete.
   */
  virtual bool decoderObservedEndStream() const { return state_.observed_decode_end_stream_; }

  /**
   * Whether a decoder filter is expected to inject more request data. The last writer wins, as
   * for the stream-level end-of-stream flag when it is rewritten by injection: a request data
   * injection sets this to the inverse of its end_stream, and the client's end of stream (last
   * data or trailers) clears it. Cases not handled:
   * - More than one filter injecting: an earlier filter injecting end_stream clears this while a
   *   later injecting filter may still hold the body.
   * - The client's end of stream arriving while a filter still holds data to inject clears this
   *   early.
   * - A filter that stops injecting without ever injecting end_stream (e.g. it gives up and
   *   continues decoding instead), or a request with trailers (e.g. ext_proc in STREAMED mode
   *   injects every chunk without end_stream and forwards the trailers afterwards), when the
   *   client's end of stream arrived before the last injection. This stays true for the rest of
   *   the stream.
   * TODO(wbpcode): handle these cases. They are not introduced by
   * envoy.reloadable_features.filter_manager_per_filter_buffer: with it disabled and
   * envoy.reloadable_features.ext_proc_inject_data_with_state_update enabled, the stream-level
   * end-of-stream flag ends up in the same state in each of them.
   */
  bool decoderInjectionPending() const { return state_.decoder_injection_pending_; }

  /**
   * Instructs the FilterManager to not create a filter chain. This makes it possible to issue
   * a local reply without the overhead of creating and traversing the filters.
   */
  void skipFilterChainCreation() {
    ASSERT(!state_.create_chain_result_.created());
    state_.create_chain_result_ = CreateChainResult(true);
  }

  virtual StreamInfo::StreamInfo& streamInfo() PURE;
  virtual const StreamInfo::StreamInfo& streamInfo() const PURE;

  enum class UpgradeResult : uint8_t { UpgradeUnneeded, UpgradeAccepted, UpgradeRejected };

  /**
   * Filter chain creation result.
   */
  class CreateChainResult {
  public:
    CreateChainResult() = default;

    /**
     * @param created whether the filter chain was created.
     * @param upgrade the upgrade result.
     */
    CreateChainResult(bool created, UpgradeResult upgrade = UpgradeResult::UpgradeUnneeded)
        : created_(created), upgrade_(upgrade) {}

    /**
     * @return whether the filter chain was created.
     */
    bool created() const { return created_; }
    /**
     * @return whether the upgrade was accepted.
     */
    bool upgradeAccepted() const { return upgrade_ == UpgradeResult::UpgradeAccepted; }
    /**
     * @return whether the upgrade was rejected.
     */
    bool upgradeRejected() const { return upgrade_ == UpgradeResult::UpgradeRejected; }

  private:
    bool created_ = false;
    UpgradeResult upgrade_ = UpgradeResult::UpgradeUnneeded;
  };

  /**
   * Set up the Encoder/Decoder filter chain.
   * @param filter_chain_factory the factory to create the filter chain.
   */
  CreateChainResult createFilterChain(const FilterChainFactory& filter_chain_factory);

  OptRef<const Network::Connection> connection() const { return connection_; }

  uint64_t streamId() const { return stream_id_; }
  Buffer::BufferMemoryAccountSharedPtr account() const { return account_; }

  // Drains all request body buffered in the filter chain, in original stream order. Used to proxy
  // the already-received body when the stream is recreated.
  Buffer::InstancePtr takeBufferedRequestData();

  void contextOnContinue(ScopeTrackedObjectStack& tracked_object_stack);

  void onDownstreamReset() { state_.saw_downstream_reset_ = true; }
  bool sawDownstreamReset() { return state_.saw_downstream_reset_; }

  virtual bool shouldLoadShed() { return false; };

  void sendGoAwayAndClose(bool graceful = false) {
    // Stop filter chain iteration for any active decoder or encoder callbacks.
    if ((state_.filter_call_state_ & FilterCallState::IsDecodingMask) ||
        state_.defer_local_reply_depth_ > 0) {
      state_.decoder_filter_chain_aborted_ = true;
    }
    if (state_.filter_call_state_ & FilterCallState::IsEncodingMask) {
      state_.encoder_filter_chain_aborted_ = true;
    }
    filter_manager_callbacks_.sendGoAwayAndClose(graceful);
  }

protected:
  struct State {
    State() = default;
    uint32_t filter_call_state_{0};
    uint32_t defer_local_reply_depth_{0};

    // Set after decoder filter chain has completed iteration. Prevents further calls to decoder
    // filters. This flag is used to determine stream completion when the independent half-close is
    // enabled.
    bool decoder_filter_chain_complete_{};

    // Set after encoder filter chain has completed iteration. Prevents further calls to encoder
    // filters. This flag is used to determine stream completion when the independent half-close is
    // enabled.
    bool encoder_filter_chain_complete_{};

    // Set `true` when the filter manager observes end stream on the decoder path (from downstream
    // client) before iteration of the decoder filter chain begins. This flag is used for setting
    // end_stream value when resuming decoder filter chain iteration.
    bool observed_decode_end_stream_{};
    // Set to the inverse of end_stream by a request data injection and cleared by the client's end
    // of stream. Only set with per-filter buffer, where injection leaves
    // observed_decode_end_stream_ untouched.
    bool decoder_injection_pending_{};
    // Set `true` when the filter manager observes end stream on the encoder path (from upstream
    // server or Envoy's local reply) before iteration of the encoder filter chain begins. This flag
    // is used for setting end_stream value when resuming encoder filter chain iteration.
    bool observed_encode_end_stream_{};

    // By default, we will assume there are no 1xx. If encode1xxHeaders
    // is ever called, this is set to true so commonContinue resumes processing the 1xx.
    bool has_1xx_headers_{};
    // These two are latched on initial header read, to determine if the original headers
    // constituted a HEAD or gRPC request, respectively.
    bool is_head_request_{};
    bool is_grpc_request_{};
    // Tracks if headers other than 100-Continue have been encoded to the codec.
    bool non_100_response_headers_encoded_{};
    // True under the stack of onLocalReply, false otherwise.
    bool under_on_local_reply_{};
    // True when a local reply or stream reset aborts filter iteration.
    bool decoder_filter_chain_aborted_{};
    bool encoder_filter_chain_aborted_{};
    bool saw_downstream_reset_{};
    bool saw_local_reset_{};
    // True when the stream was recreated.
    bool recreated_stream_{};
    // Whether the buffer high watermark of the direction applied backpressure (as opposed to
    // sending a local reply), so the low watermark only releases backpressure that was applied.
    bool request_buffer_backpressure_applied_{};
    bool response_buffer_backpressure_applied_{};

    // The following 3 members are booleans rather than part of the space-saving bitfield as they
    // are passed as arguments to functions expecting bools. Extend State using the bitfield
    // where possible.
    bool encoder_filters_streaming_{true};
    bool decoder_filters_streaming_{true};
    bool destroyed_{false};

    // Set true when a filter calls addDecodedData()/addEncodedData() during its own
    // decodeData()/encodeData() callback. Reset immediately before each data callback. Combined
    // with a frame that went from non-empty to empty across the callback, this signals the filter
    // drained the current frame into the filter-manager buffer, so commonHandleAfterDataCallback()
    // must forward the buffered data instead of the now-empty frame. See
    // https://github.com/envoyproxy/envoy/issues/46841.
    bool filter_added_data_in_data_callback_{false};

    // Result of filter chain creation.
    CreateChainResult create_chain_result_;

    // Used to track which filter is the latest filter that has received data.
    ActiveStreamEncoderFilter* latest_data_encoding_filter_{};
    ActiveStreamDecoderFilter* latest_data_decoding_filter_{};
  };

  // This scope defers a local reply sent during an out-of-band filter callback, such as
  // onHostSelected(), until the outermost scope exits. Unlike setting a FilterCallState bit, it
  // allows the callback to call continueDecoding().
  class DeferredLocalReplyScope {
  public:
    explicit DeferredLocalReplyScope(FilterManager& manager) : manager_(manager) {
      ++manager_.state_.defer_local_reply_depth_;
    }
    ~DeferredLocalReplyScope() {
      ASSERT(manager_.state_.defer_local_reply_depth_ > 0);
      if (--manager_.state_.defer_local_reply_depth_ == 0) {
        manager_.executeLocalReplyIfPrepared();
      }
    }

  private:
    FilterManager& manager_;
  };

  State& state() { return state_; }
  bool streamDestroyedOrReset() const {
    return state_.destroyed_ || state_.saw_downstream_reset_ || state_.saw_local_reset_;
  }

  // Called by sendLocalReply() before the local reply is built, for example to create the filter
  // chain so that the local reply is access logged. The default implementation does nothing.
  virtual void onBeforeLocalReply() {}
  // Returns the StreamInfo where local reply metadata (response code details and the
  // LocalReplyOwner filter state) is recorded. The default implementation returns streamInfo().
  virtual StreamInfo::StreamInfo& localReplyStreamInfo() { return streamInfo(); }
  // Finalizes the headers of a local reply before they are encoded. Called before the
  // `modify_headers` callback passed to sendLocalReply(), if any, is applied. The default
  // implementation does nothing.
  virtual void finalizeLocalReplyHeaders(ResponseHeaderMap& /*headers*/) {}
  // This hook rewrites a local reply before encoding. The default implementation sets `:status`
  // from `code` so `modify_headers` cannot leave an invalid status behind. Only
  // `DownstreamFilterManager` applies `local_reply_config` mappers and formatters. Upstream local
  // replies skip them so downstream mappers do not run before retry evaluation or format against
  // downstream `StreamInfo` on retried attempts.
  virtual void rewriteLocalReply(ResponseHeaderMap& response_headers, Code& code, std::string& body,
                                 absl::string_view& content_type);

private:
  friend class DownstreamFilterManager;
  friend class FilterManagerTestPeer;
  class FilterChainFactoryCallbacksImpl : public Http::FilterChainFactoryCallbacks {
  public:
    FilterChainFactoryCallbacksImpl(FilterManager& manager)
        : manager_(manager), route_(manager_.streamInfo().route()) {}

    void addStreamDecoderFilter(Http::StreamDecoderFilterSharedPtr filter) override {
      appendFilter(manager_.filters_, filter.get());

      appendFilter(manager_.decoder_filters_.entries_,
                   std::make_unique<ActiveStreamDecoderFilter>(manager_, std::move(filter),
                                                               filter_config_name_));
    }

    void addStreamEncoderFilter(Http::StreamEncoderFilterSharedPtr filter) override {
      appendFilter(manager_.filters_, filter.get());

      appendFilter(manager_.encoder_filters_.entries_,
                   std::make_unique<ActiveStreamEncoderFilter>(manager_, std::move(filter),
                                                               filter_config_name_));
    }

    void addStreamFilter(Http::StreamFilterSharedPtr filter) override {
      appendFilter(manager_.filters_, filter.get());

      appendFilter(manager_.decoder_filters_.entries_, std::make_unique<ActiveStreamDecoderFilter>(
                                                           manager_, filter, filter_config_name_));
      appendFilter(manager_.encoder_filters_.entries_,
                   std::make_unique<ActiveStreamEncoderFilter>(manager_, std::move(filter),
                                                               filter_config_name_));
    }

    void reserveFilters(uint32_t filter_count) override { filter_count_hint_ = filter_count; }

    void addAccessLogHandler(AccessLog::InstanceSharedPtr handler) override {
      manager_.access_log_handlers_.push_back(std::move(handler));
    }

    Event::Dispatcher& dispatcher() override { return manager_.dispatcher_; }

    absl::string_view filterConfigName() const override { return filter_config_name_; }

    void setFilterConfigName(absl::string_view name) override { filter_config_name_ = name; }

    OptRef<const Router::Route> route() const override { return route_; }

    std::optional<bool> filterDisabled(absl::string_view config_name) const override {
      return route_ ? route_->filterDisabled(config_name) : std::nullopt;
    }

    const StreamInfo::StreamInfo& streamInfo() const override { return manager_.streamInfo(); }

    RequestHeaderMapOptRef requestHeaders() const override {
      return manager_.filter_manager_callbacks_.requestHeaders();
    }

  private:
    // Reserves the hinted count when a vector takes its first filter, so a chain never allocates a
    // vector it leaves empty, such as the encoder vector of a router-only chain. A vector that
    // takes fewer filters than the hint keeps the unused slots for the stream's life. A
    // decoder-heavy chain's encoder vector does, and so does every vector when a route disables
    // most factories. Clang emits this template out of line otherwise, so it is forced inline, and
    // the hint costs one capacity compare per vector append.
    template <class T, class U>
    ABSL_ATTRIBUTE_ALWAYS_INLINE void appendFilter(std::vector<T>& filters, U&& filter) {
      if (filters.capacity() == 0) {
        filters.reserve(filter_count_hint_);
      }
      filters.emplace_back(std::forward<U>(filter));
    }

    FilterManager& manager_;
    absl::string_view filter_config_name_;
    // Reference here is safe because the callbacks are only used during filter chain creation,
    // at which point the route cannot change.
    OptRef<const Router::Route> route_;
    uint32_t filter_count_hint_{0};
  };

  // Indicates which filter to start the iteration with.
  enum class FilterIterationStartState {
    AlwaysStartFromNext,
    // Starts from the current filter if it is resuming from stopping all iteration.
    CanStartFromCurrent,
    // Starts from the current filter, e.g. one that trailers are held at but have not reached.
    AlwaysStartFromCurrent,
  };

  UpgradeResult createUpgradeFilterChain(const FilterChainFactory& filter_chain_factory,
                                         FilterChainFactoryCallbacksImpl& callbacks);

  // Returns the encoder filter to start iteration with.
  StreamEncoderFilters::Iterator
  commonEncodePrefix(ActiveStreamEncoderFilter* filter, bool end_stream,
                     FilterIterationStartState filter_iteration_start_state);
  // Returns the decoder filter to start iteration with.
  StreamDecoderFilters::Iterator
  commonDecodePrefix(ActiveStreamDecoderFilter* filter,
                     FilterIterationStartState filter_iteration_start_state);
  void addDecodedData(ActiveStreamDecoderFilter& filter, Buffer::Instance& data, bool streaming);
  RequestTrailerMap& addDecodedTrailers();
  MetadataMapVector& addDecodedMetadata();
  // Helper function for the case where we have a header only request, but a filter adds a body
  // to it.
  void maybeContinueDecoding(StreamDecoderFilters::Iterator maybe_continue_data_entry);
  void decodeHeaders(ActiveStreamDecoderFilter* filter, RequestHeaderMap& headers, bool end_stream);
  // Sends data through decoding filter chains. filter_iteration_start_state indicates which
  // filter to start the iteration with.
  void decodeData(ActiveStreamDecoderFilter* filter, Buffer::Instance& data, bool end_stream,
                  FilterIterationStartState filter_iteration_start_state);
  void decodeTrailers(ActiveStreamDecoderFilter* filter, RequestTrailerMap& trailers,
                      FilterIterationStartState filter_iteration_start_state =
                          FilterIterationStartState::CanStartFromCurrent);
  // Forwards the request trailers from the filter holding them.
  void forwardRequestTrailers();
  void decodeMetadata(ActiveStreamDecoderFilter* filter, MetadataMap& metadata_map);
  void addEncodedData(ActiveStreamEncoderFilter& filter, Buffer::Instance& data, bool streaming);
  ResponseTrailerMap& addEncodedTrailers();
  void encode1xxHeaders(ActiveStreamEncoderFilter* filter, ResponseHeaderMap& headers);
  // As with most of the encode functions, this runs encodeHeaders on various
  // filters before calling encodeHeadersInternal which does final header munging and passes the
  // headers to the encoder.
  void maybeContinueEncoding(StreamEncoderFilters::Iterator maybe_continue_data_entry);
  void encodeHeaders(ActiveStreamEncoderFilter* filter, ResponseHeaderMap& headers,
                     bool end_stream);
  // Sends data through encoding filter chains. filter_iteration_start_state indicates which
  // filter to start the iteration with, and finally calls encodeDataInternal
  // to update stats, do end stream bookkeeping, and send the data to encoder.
  void encodeData(ActiveStreamEncoderFilter* filter, Buffer::Instance& data, bool end_stream,
                  FilterIterationStartState filter_iteration_start_state);
  void encodeTrailers(ActiveStreamEncoderFilter* filter, ResponseTrailerMap& trailers,
                      FilterIterationStartState filter_iteration_start_state =
                          FilterIterationStartState::CanStartFromCurrent);
  // See forwardRequestTrailers().
  void forwardResponseTrailers();
  void encodeMetadata(ActiveStreamEncoderFilter* filter, MetadataMapPtr&& metadata_map_ptr);
  bool hasSavedResponseMetadata() const;
  void encodeSavedResponseMetadataToCodec();

  // Returns true if new metadata is decoded. Otherwise, returns false.
  bool processNewlyAddedMetadata();

  // Watermark callbacks of the request and response body buffers. The local reply for a too large
  // body is sent on behalf of the owner filter, or by the filter manager itself if it is null.
  void requestDataTooLarge(ActiveStreamFilterBase* owner);
  void requestDataDrained();
  void responseDataTooLarge(ActiveStreamFilterBase* owner);
  void responseDataDrained();

  // Returns true if filter has stopped iteration for all frame types. Otherwise, returns false.
  // filter_streaming is the variable to indicate if stream is streaming, and its value may be
  // changed by the function.
  bool handleDataIfStopAll(ActiveStreamFilterBase& filter, Buffer::Instance& data,
                           bool& filter_streaming, bool end_stream);

  MetadataMapVector* getRequestMetadataMapVector() {
    if (request_metadata_map_vector_ == nullptr) {
      request_metadata_map_vector_ = std::make_unique<MetadataMapVector>();
    }
    return request_metadata_map_vector_.get();
  }

  // Returns true if the decoder filter chain should not process any more frames.
  // This includes cases where the chain was explicitly aborted (e.g., local reply)
  // or where the downstream connection has been reset.
  bool stopDecoderFilterChain() {
    return state_.decoder_filter_chain_aborted_ || state_.saw_downstream_reset_;
  }

  bool stopEncoderFilterChain() { return state_.encoder_filter_chain_aborted_; }

  bool isTerminalDecoderFilter(const ActiveStreamDecoderFilter& filter) const;

  // Executes any prepared local reply and disarms the request timeout on an aborted decode path.
  void finishAbortedDecode(bool end_stream);

  /**
   * Called before local reply is made by the filter manager.
   * @param data the data associated with the local reply.
   */
  void onLocalReply(StreamFilterBase::LocalReplyData& data);

  /**
   * Sends a local reply by constructing a response and passing it through all the encoder
   * filters. The resulting response will be passed out via the FilterManagerCallbacks.
   * This will be deprecated in favor of prepareLocalReplyViaFilterChain.
   */
  void sendLocalReplyViaFilterChain(
      bool is_grpc_request, Code code, absl::string_view body,
      const std::function<void(ResponseHeaderMap& headers)>& modify_headers, bool is_head_request,
      const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details);

  /**
   * Prepares a local reply that will be sent along the encoder filters in
   * executeLocalReplyIfPrepared.
   */
  void prepareLocalReplyViaFilterChain(
      bool is_grpc_request, Code code, absl::string_view body,
      const std::function<void(ResponseHeaderMap& headers)>& modify_headers, bool is_head_request,
      const std::optional<Grpc::Status::GrpcStatus> grpc_status, absl::string_view details);

  /**
   * Executes a prepared, but not yet propagated, local reply.
   * Prepared local replies can occur in the decoder filter chain iteration.
   */
  void executeLocalReplyIfPrepared();

  /**
   * Sends a local reply by constructing a response and skipping the encoder filters. The
   * resulting response will be passed out via the FilterManagerCallbacks.
   */
  void sendDirectLocalReply(Code code, absl::string_view body,
                            const std::function<void(ResponseHeaderMap& headers)>& modify_headers,
                            bool is_head_request,
                            const std::optional<Grpc::Status::GrpcStatus> grpc_status);

  FilterManagerCallbacks& filter_manager_callbacks_;
  Event::Dispatcher& dispatcher_;
  // This is unset if there is no downstream connection, e.g. for health check or
  // async requests.
  OptRef<const Network::Connection> connection_;
  const uint64_t stream_id_;
  Buffer::BufferMemoryAccountSharedPtr account_;
  const bool proxy_100_continue_;
  // Runtime flags latched when the filter manager is created, so the end_stream handling stays
  // consistent for the lifetime of the stream.
  const bool per_filter_buffer_;
  const bool inject_data_with_state_update_;
  // Apply the buffer limit across the per-filter buffers. Declared before the filters so they
  // outlive the buffers that report to them. The local reply for a too large body is owned by the
  // filter whose processing exceeded the limit, if any.
  // TODO(wbpcode): the streaming flag is stream-level and the limit is latched like a single
  // WatermarkBuffer, so once a streaming filter raises the watermark, a later buffering filter
  // growing past the limit is never escalated to a local reply. Same as the shared buffer path.
  PerFilterBufferTracker request_buffer_tracker_;
  PerFilterBufferTracker response_buffer_tracker_;
  // Runtime flag latched when the filter manager is created, so the trailers handling stays
  // consistent for the lifetime of the stream.
  const bool forward_held_trailers_;
  // Runtime flag latched when the filter manager is created: whether a request must use the POST
  // method to be treated as gRPC when formatting local replies.
  const bool grpc_local_reply_requires_post_;

  StreamDecoderFilters decoder_filters_;
  StreamEncoderFilters encoder_filters_;
  std::vector<StreamFilterBase*> filters_;

  // The single position holding the trailers of a direction. Trailers are held by the filter that
  // added them, then by each filter they reach while being forwarded, until they leave the chain.
  // They are forwarded from the holder only while it is iterating, and forwarding updates the
  // holder before any callback runs, so whichever path forwards them first (the end of a data
  // pass, or commonContinue()) is the only one.
  template <class Filter> struct TrailersState {
    Filter* filter_{};
    // Whether filter_ added or processed the trailers, so they continue after it. Otherwise they
    // are parked before filter_, which stopped all iteration, and continue from it.
    bool processed_{};
  };
  TrailersState<ActiveStreamDecoderFilter> request_trailers_state_;
  TrailersState<ActiveStreamEncoderFilter> response_trailers_state_;
  AccessLog::InstanceSharedPtrVector access_log_handlers_;

  // Stores metadata added in the decoding filter that is being processed. Will be cleared before
  // processing the next filter. The storage is created on demand. We need to store metadata
  // temporarily in the filter in case the filter has stopped all while processing headers.
  std::unique_ptr<MetadataMapVector> request_metadata_map_vector_;
  Buffer::InstancePtr buffered_response_data_;
  Buffer::InstancePtr buffered_request_data_;
  uint64_t buffer_limit_{0};

  // Reentrancy-safe watermark callback list. Owns the current watermark depth and tracks each
  // subscriber's delivered depth so nested high/low updates cannot invert callback order (e.g.
  // delivering a low before a high to a later subscriber), while clearing removed slots during
  // fanout instead of erasing them mid-iteration.
  template <typename Callback> class WatermarkCallbackList {
  public:
    uint32_t depth() const { return depth_; }

    void incrementDepth() { ++depth_; }

    void decrementDepth() {
      if (depth_ == 0) [[unlikely]] {
        IS_ENVOY_BUG("HTTP filter manager watermark callback underflow");
        return;
      }
      --depth_;
    }

    void onHighWatermark() {
      incrementDepth();
      sync();
    }

    void onLowWatermark() {
      if (depth_ == 0) [[unlikely]] {
        IS_ENVOY_BUG("HTTP filter manager watermark callback underflow");
        return;
      }
      --depth_;
      sync();
    }

    // Registers a subscriber at depth 0 and catches it up to the current depth_. If called while
    // sync() is active, the entry is appended at the tail and caught up by the outermost sync().
    void add(Callback& cb) {
      ASSERT(find(cb) == callbacks_.end());
      callbacks_.push_back(Entry{&cb, 0});
      if (depth_ > 0) {
        sync();
      }
    }

    // Unregisters a subscriber. Marks the slot null while sync() is active so the active loop
    // never sees shifted indices; sync() compacts null slots once it finishes.
    // `callback`: callback to remove from the list.
    // `allow_empty`: if true, allows for calling `remove` even if every entry in `this` is nulled.
    void remove(Callback& cb, bool allow_empty) {
      auto it = find(cb);
      if (it == callbacks_.end()) {
        ASSERT(allow_empty && std::all_of(callbacks_.begin(), callbacks_.end(),
                                          [](const Entry& e) { return e.cb == nullptr; }));
        return;
      }
      if (syncing_) {
        // We can't just erase because we are currently iterating through the list of
        // callbacks. Mark the callback as null.
        it->cb = nullptr;
      } else {
        callbacks_.erase(it);
      }
    }

    // Converges every live subscriber's delivered_depth to depth_; i.e. at the end of this
    // function call, every `Entry` has `delivered_depth == depth_`.
    //
    // Only the outermost sync() triggers callbacks: nested onHighWatermark(), onLowWatermark(), or
    // add() calls update depth_/callbacks_ and return immediately so the outermost loop delivers
    // callbacks in order after the active callback returns. That prevents an earlier subscriber
    // that lowers depth_ inside its high callback from delivering a low before a matching high to a
    // later subscriber.
    //
    // Loop invariant: on starting index i, every live subscriber in [0..i-1] has
    // delivered_depth == depth_before. The inner loop steps subscriber i all the way to depth_,
    // re-indexing callbacks_[i] on every step so push_back() reallocation during a reentrant add()
    // cannot dangle, and updating delivered_depth before invoking each callback so any nested
    // change sees it as already delivered.
    //
    // If depth_ is unchanged after subscriber i converges (or i == 0), all live subscribers in
    // [0..i] match depth_ and iteration advances linearly (single O(S) pass for normal updates,
    // O(S + D) for mid-stream add() catch-up). Only when i > 0 and a callback changed depth_ do
    // earlier entries [0..i-1] lag behind, restarting from 0. Entries appended by add() land at
    // the tail and are visited as i advances.
    void sync() {
      if (syncing_ || callbacks_.empty()) {
        return;
      }
      syncing_ = true;
      size_t i = 0;
      while (i < callbacks_.size()) {
        const uint32_t depth_before = depth_;
        while (callbacks_[i].cb != nullptr && callbacks_[i].delivered_depth != depth_) {
          if (callbacks_[i].delivered_depth < depth_) {
            ++callbacks_[i].delivered_depth;
            callbacks_[i].cb->onAboveWriteBufferHighWatermark();
          } else {
            --callbacks_[i].delivered_depth;
            callbacks_[i].cb->onBelowWriteBufferLowWatermark();
          }
        }
        // Restart from 0 only if a callback changed depth_ and earlier subscribers [0..i-1] exist
        // to reconcile against the new depth_.
        i = (i > 0 && depth_ != depth_before) ? 0 : i + 1;
      }
      // Compact any entries marked null by remove() during fanout before re-enabling direct
      // erasures.
      callbacks_.erase(std::remove_if(callbacks_.begin(), callbacks_.end(),
                                      [](const Entry& e) { return e.cb == nullptr; }),
                       callbacks_.end());
      syncing_ = false;
    }

  private:
    struct Entry {
      // Null once cleared by remove() during an active sync(); compacted when sync() exits.
      Callback* cb;
      // Net high-watermark callbacks delivered to cb (highs minus lows). Starts at 0 on add() and
      // converges toward depth_ in sync(), so cb never receives a low before a matching high even
      // if another subscriber lowers depth_ mid-fanout.
      uint32_t delivered_depth;
    };

    auto find(Callback& cb) {
      return std::find_if(callbacks_.begin(), callbacks_.end(),
                          [&cb](const Entry& e) { return e.cb == &cb; });
    }

    absl::InlinedVector<Entry, 2> callbacks_;
    // Current outstanding high-watermark count for this direction.
    uint32_t depth_{0};
    // True while the outermost sync() is running; suppresses nested fanout and tells remove() to
    // mark slots null instead of erasing them mid-iteration.
    bool syncing_{false};
  };

  uint32_t encoder_filter_high_watermark_count_{0};
  WatermarkCallbackList<DownstreamWatermarkCallbacks> watermark_callbacks_;
  WatermarkCallbackList<DownstreamWatermarkCallbacks> sidestream_watermark_callbacks_;
  // Upstream-request watermark subscribers and the outstanding high-watermark depth, so a filter
  // subscribing mid-stream is brought up to the current back-pressure state.
  WatermarkCallbackList<UpstreamWatermarkCallbacks> upstream_watermark_callbacks_;
  Network::Socket::OptionsSharedPtr upstream_options_;
  Upstream::LoadBalancerContext::OverrideHost upstream_override_host_;

  // TODO(snowp): Once FM has been moved to its own file we'll make these private classes of FM,
  // at which point they no longer need to be friends.
  friend ActiveStreamFilterBase;
  friend ActiveStreamDecoderFilter;
  friend ActiveStreamEncoderFilter;

  /**
   * Flags that keep track of which filter calls are currently in progress.
   */
  // clang-format off
  struct FilterCallState {
    static constexpr uint32_t DecodeHeaders   = 0x01;
    static constexpr uint32_t DecodeData      = 0x02;
    static constexpr uint32_t DecodeMetadata  = 0x04;
    static constexpr uint32_t DecodeTrailers  = 0x08;
    static constexpr uint32_t EncodeHeaders   = 0x10;
    static constexpr uint32_t EncodeData      = 0x20;
    static constexpr uint32_t EncodeMetadata  = 0x40;
    static constexpr uint32_t EncodeTrailers  = 0x80;
    // Encode1xxHeaders is a bit of a special state as 1xx
    // headers may be sent during request processing. This state is only used
    // to verify we do not encode1xx headers more than once per
    // filter.
    static constexpr uint32_t Encode1xxHeaders  = 0x100;
    // Used to indicate that one of the following conditions is true:
    // 1. The filter manager is processing the final [En|De]codeData frame.
    // 2. The filter manager is in [En|De]codeHeaders and is processing a
    //    header-only request or response.
    static constexpr uint32_t EndOfStream = 0x200;
    static constexpr uint32_t DecodeComplete = 0x400;
    static constexpr uint32_t EncodeComplete = 0x800;

    // Masks for filter call state.
    static constexpr uint32_t IsDecodingMask =
        DecodeHeaders | DecodeData | DecodeMetadata | DecodeTrailers | DecodeComplete;
    static constexpr uint32_t IsEncodingMask =
        EncodeHeaders | Encode1xxHeaders | EncodeData | EncodeMetadata | EncodeTrailers |
        EncodeComplete;
  };
  // clang-format on

  State state_;
  Utility::PreparedLocalReplyPtr prepared_local_reply_{nullptr};
};

// The DownstreamFilterManager customizes the FilterManager local reply hooks for the downstream
// stream: it rewrites local replies with the configured LocalReply::LocalReply, creates the filter
// chain before a local reply so that it is access logged, and supports downstream filter load
// shedding.
class DownstreamFilterManager : public FilterManager {
public:
  DownstreamFilterManager(FilterManagerCallbacks& filter_manager_callbacks,
                          Event::Dispatcher& dispatcher, const Network::Connection& connection,
                          uint64_t stream_id, Buffer::BufferMemoryAccountSharedPtr account,
                          bool proxy_100_continue, uint32_t buffer_limit,
                          FilterChainFactory& filter_chain_factory,
                          const LocalReply::LocalReply& local_reply, Http::Protocol protocol,
                          TimeSource& time_source,
                          StreamInfo::FilterStateSharedPtr parent_filter_state,
                          Server::OverloadManager& overload_manager)
      : FilterManager(filter_manager_callbacks, dispatcher, connection, stream_id, account,
                      proxy_100_continue, buffer_limit),
        stream_info_(protocol, time_source, connection.connectionInfoProviderSharedPtr(),
                     StreamInfo::FilterState::LifeSpan::FilterChain,
                     std::move(parent_filter_state)),
        local_reply_(local_reply), filter_chain_factory_(filter_chain_factory),
        downstream_filter_load_shed_point_(overload_manager.getLoadShedPoint(
            Server::LoadShedPointName::get().HttpDownstreamFilterCheck)) {
    ENVOY_LOG_ONCE_IF(
        trace, downstream_filter_load_shed_point_ == nullptr,
        "LoadShedPoint envoy.load_shed_points.http_downstream_filter_check is not found. "
        "Is it configured?");
  }

  // TODO(snowp): This should probably return a StreamInfo instead of the impl.
  StreamInfo::StreamInfoImpl& streamInfo() override { return stream_info_; }
  const StreamInfo::StreamInfoImpl& streamInfo() const override { return stream_info_; }

  void setDownstreamRemoteAddress(
      const Network::Address::InstanceConstSharedPtr& downstream_remote_address) {
    stream_info_.setDownstreamRemoteAddress(downstream_remote_address);
  }

  CreateChainResult createDownstreamFilterChain();

  /**
   * Return true if the timestamp of the downstream end_stream was recorded.
   * For the HCM to handle the case of internal redirects, timeout error replies
   * and stream resets on premature upstream response.
   */
  bool hasLastDownstreamByteReceived() const {
    return streamInfo().downstreamTiming() &&
           streamInfo().downstreamTiming()->lastDownstreamRxByteReceived().has_value();
  }

  bool shouldLoadShed() override {
    return downstream_filter_load_shed_point_ != nullptr &&
           downstream_filter_load_shed_point_->shouldShedLoad();
  }

protected:
  void onBeforeLocalReply() override {
    // For early error handling, do a best-effort attempt to create a filter chain
    // to ensure access logging. If the filter chain already exists this will be
    // a no-op.
    createDownstreamFilterChain();
  }
  void finalizeLocalReplyHeaders(ResponseHeaderMap& headers) override;
  void rewriteLocalReply(ResponseHeaderMap& response_headers, Code& code, std::string& body,
                         absl::string_view& content_type) override;

private:
  OverridableRemoteConnectionInfoSetterStreamInfo stream_info_;
  const LocalReply::LocalReply& local_reply_;
  const FilterChainFactory& filter_chain_factory_;
  Server::LoadShedPoint* downstream_filter_load_shed_point_{nullptr};
};

} // namespace Http
} // namespace Envoy
