#pragma once

#include <atomic>
#include <deque>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"

#include "source/common/tracing/null_span_impl.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/scheduler.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"
#include "source/extensions/filters/http/dynamic_modules/filter_config.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

using namespace Envoy::Http;

/**
 * A filter that uses a dynamic module and corresponds to a single HTTP stream.
 */
class DynamicModuleHttpFilter : public Http::StreamFilter,
                                public std::enable_shared_from_this<DynamicModuleHttpFilter>,
                                public Logger::Loggable<Logger::Id::dynamic_modules>,
                                public Http::DownstreamWatermarkCallbacks {
public:
  DynamicModuleHttpFilter(DynamicModuleHttpFilterConfigSharedPtr config,
                          Stats::SymbolTable& symbol_table, uint32_t worker_index)
      : config_(config), symbol_table_(symbol_table), worker_index_(worker_index) {}
  ~DynamicModuleHttpFilter() override;

  /**
   * Initializes the in-module filter.
   */
  void initializeInModuleFilter();

  // ---------- Http::StreamFilterBase ------------
  void onStreamComplete() override;
  void onDestroy() override;
  Http::LocalErrorStatus onLocalReply(const Http::StreamFilterBase::LocalReplyData& data) override;

  // ----------  Http::StreamDecoderFilter  ----------
  FilterHeadersStatus decodeHeaders(RequestHeaderMap& headers, bool end_stream) override;
  FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  FilterTrailersStatus decodeTrailers(RequestTrailerMap&) override;
  FilterMetadataStatus decodeMetadata(MetadataMap&) override;
  void setDecoderFilterCallbacks(StreamDecoderFilterCallbacks& callbacks) override {
    decoder_callbacks_ = &callbacks;
    cached_dispatcher_.store(&callbacks.dispatcher(), std::memory_order_release);
    if (scheduler_target_ != nullptr && !destroyed_) {
      scheduler_target_->initialize(callbacks.dispatcher(), weak_from_this());
    }
    // Registration is deferred until the in-module filter exists: the factory wires callbacks
    // before initializeInModuleFilter(), and addDownstreamWatermarkCallbacks() synchronously
    // replays any pending onAboveWriteBufferHighWatermark() into the newly registered callback.
    maybeRegisterDownstreamWatermarkCallbacks();
  }
  void decodeComplete() override;

  // ----------  Http::StreamEncoderFilter  ----------
  Filter1xxHeadersStatus encode1xxHeaders(ResponseHeaderMap&) override;
  FilterHeadersStatus encodeHeaders(ResponseHeaderMap& headers, bool end_stream) override;
  FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
  FilterTrailersStatus encodeTrailers(ResponseTrailerMap&) override;
  FilterMetadataStatus encodeMetadata(MetadataMap&) override;
  void setEncoderFilterCallbacks(StreamEncoderFilterCallbacks& callbacks) override {
    encoder_callbacks_ = &callbacks;
  }
  void encodeComplete() override;

  bool isDestroyed() const { return destroyed_; }

  /**
   * Returns true when the module may not send a response, reset or recreate the stream, send an
   * immediate go away, continue the filter chain, add buffered data or inject data now, and logs
   * the dropped operation. The local reply hook
   * runs with a local reply already in progress, where the filter manager asserts that none starts
   * and where these operations would re-enter it, and the stream has already completed afterwards.
   * The module's call is dropped, as one after destroy is.
   * @param operation names the dropped operation for the log.
   */
  bool streamControlBlocked(absl::string_view operation);

  // RAII guard placed at each event hook that can invoke a module filter-state or metadata getter.
  // Nested hooks share the outermost scope, so the returned views stay valid until the outermost
  // hook returns and are then cleared.
  class HookScope {
  public:
    explicit HookScope(DynamicModuleHttpFilter& filter) : filter_(filter) { ++filter_.hook_depth_; }
    ~HookScope() {
      if (--filter_.hook_depth_ == 0) {
        filter_.filter_state_scratch_.clear();
        filter_.metadata_scratch_.clear();
      }
    }

  private:
    DynamicModuleHttpFilter& filter_;
  };

  // Test-only accessor for the number of buffered filter-state getter results.
  size_t filterStateScratchSizeForTest() const { return filter_state_scratch_.size(); }

  // Test-only accessor for the number of buffered host metadata snapshots.
  size_t metadataScratchSizeForTest() const { return metadata_scratch_.size(); }

  /**
   * Returns the worker dispatcher this filter is running on; safe to call from any thread.
   * Returns nullptr until callbacks are wired and after `onDestroy()`.
   */
  Event::Dispatcher* dispatcher() { return cached_dispatcher_.load(std::memory_order_acquire); }

  /**
   * Returns the target that the schedulers of this filter post through, creating it on first use.
   * Must be called on the worker thread of the filter.
   */
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleHttpFilter>& ensureSchedulerTarget();

  // Test-only accessor for the scheduler target, which is null until a scheduler is created.
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleHttpFilter>&
  schedulerTargetForTest() const {
    return scheduler_target_;
  }

  // ----------  Http::DownstreamWatermarkCallbacks  ----------
  void onAboveWriteBufferHighWatermark() override;
  void onBelowWriteBufferLowWatermark() override;

  // The upstream watermark callbacks, which reach the module only when its configuration enabled
  // the upstream watermark hooks.
  void onUpstreamAboveWriteBufferHighWatermark();
  void onUpstreamBelowWriteBufferLowWatermark();

  // Test-only accessor for the callbacks the filter registers for upstream watermarks.
  Http::UpstreamWatermarkCallbacks& upstreamWatermarkCallbacksForTest() {
    return upstream_watermark_callbacks_;
  }

  void sendLocalReply(Code code, absl::string_view body,
                      std::function<void(ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details);

  // Drive the response encoder directly for the streaming-response ABI. These set
  // sent_local_reply_ so the module's own encode hooks are not re-entered for the response it is
  // producing, matching sendLocalReply.
  void sendResponseHeaders(ResponseHeaderMapPtr&& headers, bool end_stream);
  void sendResponseData(Buffer::Instance& data, bool end_stream);
  void sendResponseTrailers(ResponseTrailerMapPtr&& trailers);

  // The callbacks for the filter. Worker-thread only; foreign threads must use `dispatcher()`.
  // They are only valid until onDestroy() is called.
  StreamDecoderFilterCallbacks* decoder_callbacks_ = nullptr;
  StreamEncoderFilterCallbacks* encoder_callbacks_ = nullptr;
  bool destroyed_ = false;

  // These are used to hold the current chunk of the request/response body during the decodeData and
  // encodeData callbacks. It is only valid during the call and should not be used outside of the
  // call.
  Buffer::Instance* current_request_body_ = nullptr;
  Buffer::Instance* current_response_body_ = nullptr;

  // Scratch buffers for values returned by filter-state and metadata getters. They must
  // outlive the getter call so the module can read them until the current event hook returns. The
  // deque keeps stable element addresses, so appending a serialized value never invalidates an
  // earlier view. Host metadata is held by shared pointer, so its pointee stays valid regardless
  // of vector growth.
  std::deque<std::string> filter_state_scratch_;
  std::vector<Upstream::MetadataConstSharedPtr> metadata_scratch_;

  // Depth of nested event hooks. The scratch buffers are cleared when the outermost hook returns.
  uint32_t hook_depth_ = 0;

  /**
   * Helper to get the correct callbacks.
   */
  Http::StreamFilterCallbacks* callbacks() {
    if (decoder_callbacks_) {
      return decoder_callbacks_;
    } else if (encoder_callbacks_) {
      return encoder_callbacks_;
    } else {
      return nullptr;
    }
  }

  RequestHeaderMapOptRef requestHeaders() {
    if (decoder_callbacks_) {
      return decoder_callbacks_->requestHeaders();
    }
    return std::nullopt;
  }

  RequestTrailerMapOptRef requestTrailers() {
    if (decoder_callbacks_) {
      return decoder_callbacks_->requestTrailers();
    }
    return std::nullopt;
  }

  ResponseHeaderMapOptRef responseHeaders() {
    if (encoder_callbacks_) {
      return encoder_callbacks_->responseHeaders();
    }
    return std::nullopt;
  }

  ResponseTrailerMapOptRef responseTrailers() {
    if (encoder_callbacks_) {
      return encoder_callbacks_->responseTrailers();
    }
    return std::nullopt;
  }

  /**
   * Helper to get the downstream information of the stream.
   */
  StreamInfo::StreamInfo* streamInfo() {
    auto cb = callbacks();
    if (cb) {
      return &cb->streamInfo();
    }
    return nullptr;
  }

  /**
   * Helper to get the upstream information of the stream.
   */
  StreamInfo::UpstreamInfo* upstreamInfo() {
    auto stream_info = streamInfo();
    if (stream_info) {
      return stream_info->upstreamInfo().get();
    }
    return nullptr;
  }

  /**
   * Helper to get the connection information
   */
  OptRef<const Network::Connection> connection() {
    auto cb = callbacks();
    if (cb == nullptr) {
      return {};
    }
    return cb->connection();
  }

  /**
   * Helper to get the active tracing span for this stream.
   * Returns a reference to a NullSpan if tracing is not enabled.
   */
  Tracing::Span& activeSpan() {
    auto cb = callbacks();
    if (cb) {
      return cb->activeSpan();
    }
    return Tracing::NullSpan::instance();
  }

  /**
   * This is called when an event is scheduled via DynamicModuleHttpFilterScheduler::commit.
   */
  void onScheduled(uint64_t event_id);

  /**
   * This can be used to continue the decoding of the HTTP request after the processing has been
   * stopped at decodeHeaders, decodeData or decodeTrailers. A call while the request is iterating
   * is ignored, since the filter manager forbids a repeat continue.
   */
  void continueDecoding();

  /**
   * This can be used to continue the encoding of the HTTP response after the processing has been
   * stopped at encodeHeaders, encodeData or encodeTrailers. A call while the response is iterating
   * is ignored, since the filter manager forbids a repeat continue.
   */
  void continueEncoding();

  /**
   * Sends the data to the filters after this one as request body, through
   * injectDecodedDataToFilterChain(). Returns false and sends nothing when the filter manager may
   * not take it now, as envoy_dynamic_module_callback_http_inject_request_data documents.
   */
  bool injectRequestData(absl::string_view data, bool end_stream);

  /**
   * The response counterpart of injectRequestData(), through injectEncodedDataToFilterChain().
   */
  bool injectResponseData(absl::string_view data, bool end_stream);

  /**
   * Sends an HTTP callout to the specified cluster with the given message.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  /**
   * Starts a streamable HTTP callout to the specified cluster with the given message.
   * Returns a stream handle that can be used to reset the stream.
   */
  envoy_dynamic_module_type_http_callout_init_result
  startHttpStream(uint64_t* stream_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, bool end_stream,
                  uint64_t timeout_milliseconds);

  /**
   * Resets an ongoing streamable HTTP callout stream.
   */
  void resetHttpStream(uint64_t stream_id);

  /**
   * Sends data on an ongoing streamable HTTP callout stream.
   */
  bool sendStreamData(uint64_t stream_id, Buffer::Instance& data, bool end_stream);

  /**
   * Sends trailers on an ongoing streamable HTTP callout stream.
   */
  bool sendStreamTrailers(uint64_t stream_id, Http::RequestTrailerMapPtr trailers);

  bool hasConfig() const { return config_ != nullptr; }
  const DynamicModuleHttpFilterConfig& getFilterConfig() const { return *config_; }
  const DynamicModuleHttpFilterConfigSharedPtr& getFilterConfigSharedPtr() const { return config_; }
  Stats::SymbolTable& symbolTable() { return symbol_table_; }

  /**
   * Returns the worker index assigned to this filter.
   */
  uint32_t workerIndex() const { return worker_index_; }

private:
  /**
   * This is a helper function to get the `this` pointer as a void pointer which is passed to the
   * various event hooks.
   */
  void* thisAsVoidPtr() { return static_cast<void*>(this); }

  /**
   * Detaches from the module, cancels the pending callouts and streams, and destroys the in-module
   * filter. When `dispatcher` is given the destroy hook runs from its deferred deletion list, so
   * that the in-module filter outlives any module event hook on the stack. Subsequent calls are a
   * no-op.
   */
  void destroy(OptRef<Event::Dispatcher> dispatcher = {});

  /**
   * Removes the stream and reports its reset to the module, unless the filter is destroyed.
   */
  void reportHttpStreamReset(uint64_t stream_id);

  /**
   * Registers this filter for downstream watermark callbacks, and for upstream ones when the
   * configuration enabled the upstream watermark hooks, once both decoder callbacks have been set
   * and the in-module filter has been constructed. Idempotent; safe to call from either entry point
   * regardless of which runs first.
   */
  void maybeRegisterDownstreamWatermarkCallbacks();

  // Forwards the upstream watermark callbacks to the filter. It is a separate object because
  // Http::UpstreamWatermarkCallbacks has the same method names as the
  // Http::DownstreamWatermarkCallbacks the filter implements.
  class UpstreamWatermarkCallbacksImpl : public Http::UpstreamWatermarkCallbacks {
  public:
    explicit UpstreamWatermarkCallbacksImpl(DynamicModuleHttpFilter& filter) : filter_(filter) {}
    void onAboveWriteBufferHighWatermark() override {
      filter_.onUpstreamAboveWriteBufferHighWatermark();
    }
    void onBelowWriteBufferLowWatermark() override {
      filter_.onUpstreamBelowWriteBufferLowWatermark();
    }

  private:
    DynamicModuleHttpFilter& filter_;
  };

  // RAII guard placed at each filter manager callback that calls the module: the decode and encode
  // headers, data and trailers callbacks and the watermark callbacks. The filter manager is
  // iterating while one runs, so the module may not inject data from inside it. The scheduled and
  // callout hooks run outside the filter chain and do not take it.
  class FilterChainCallbackScope {
  public:
    explicit FilterChainCallbackScope(DynamicModuleHttpFilter& filter) : filter_(filter) {
      ++filter_.filter_chain_callback_depth_;
    }
    ~FilterChainCallbackScope() { --filter_.filter_chain_callback_depth_; }

  private:
    DynamicModuleHttpFilter& filter_;
  };

  // Depth of nested filter manager callbacks. See FilterChainCallbackScope.
  uint32_t filter_chain_callback_depth_ = 0;

  // Returns true, and logs why, when an injection may not run now: when streamControlBlocked()
  // blocks it, after this filter sent its own response, before the headers of the direction reached
  // this filter, while a filter manager callback of this filter runs, after the end of the
  // direction passed it, or for an end while this filter does not hold the end of the direction.
  bool injectBlocked(absl::string_view operation, Http::StreamFilterCallbacks& callbacks,
                     bool headers_received, bool end_passed, bool ends_without_the_end);

  // Set once decodeHeaders() or encodeHeaders() reaches this filter. Injected data first passes the
  // headers on with injectDecodedHeadersToFilterChain() or injectEncodedHeadersToFilterChain(), so
  // an injection before the headers reach this filter would send them past an earlier filter that
  // still stops them.
  bool request_headers_received_ = false;
  bool response_headers_received_ = false;

  // Set once the end of the direction left this filter, or the filter manager holds it at this
  // filter to send on later: when a headers or body callback that saw the end returns any status
  // but `ContinueAndDontEndStream` or `StopIterationNoBuffer`, when a trailers callback lets the
  // trailers on, when a continue releases trailers this filter held, and when an injection ends the
  // direction. An injection after that would send data past the end of the stream, which the
  // filter manager drops on the request and passes to the codec on the response.
  bool request_end_passed_ = false;
  bool response_end_passed_ = false;

  // Set when a headers hook returns `ContinueAndDontEndStream` on the end of the stream, or a body
  // hook holds the chunk that ends it with `StopIterationNoBuffer`. The filter then holds the end
  // of its direction, and only then may an injection end the stream. An injected end before the
  // stream's own end reaches the filter would leave the client's later frames behind the end, which
  // the filter manager asserts against.
  bool request_end_held_ = false;
  bool response_end_held_ = false;

  // Set while a trailers callback holds the trailers with StopIteration. Data may still be injected
  // ahead of them, as the filter manager ends the stream with the trailers, but not the end of the
  // stream, which would come before trailers that are still to follow.
  bool request_trailers_held_ = false;
  bool response_trailers_held_ = false;

  // True when the decode or encode direction is in the continue state. Tracked per direction to
  // avoid prohibited repeat continueDecoding() or continueEncoding() calls, and so a continue in
  // one direction never suppresses a resume in the other. Each headers, body or trailers hook that
  // calls the module sets its direction's flag from the module's status, true when the filter
  // manager keeps the filter iterating and false when it stops it, and one the configuration
  // disables sets it true.
  // continueDecoding() or continueEncoding() set it true before calling the filter manager, and the
  // encodeData() and encodeTrailers() early returns, which skip the module after a local reply or
  // when it has no filter, set the encode flag true, since their Continue resumes the filter. The
  // metadata and 1xx hooks leave both alone, since passing those frames on does not resume a
  // direction the module stopped. Nothing else writes one.
  // Both start true, as the filter manager starts every filter iterating, so a continue before a
  // hook stops the direction is ignored instead of resuming headers that have not reached the
  // filter.
  bool decode_in_continue_ = true;
  bool encode_in_continue_ = true;

  // This helps to avoid reentering the module when sending a local reply. For example, if
  // sendLocalReply() is called, encodeHeaders and encodeData will be called again inline on top of
  // the stack calling it, which can be problematic. For example, with Rust, that might cause
  // multiple mutable borrows of the same object. In practice, a module shouldn't need its encode
  // hooks called for local reply contents, so we just skip them with this flag. The
  // streaming-response ABI (sendResponseHeaders and friends) sets it for the same reason.
  bool sent_local_reply_ = false;

  // True while the module's local reply hook runs, and once the stream completed, whether or not
  // the configuration disabled the stream complete hook. See streamControlBlocked().
  bool in_local_reply_hook_ = false;
  bool stream_completed_ = false;

  const DynamicModuleHttpFilterConfigSharedPtr config_ = nullptr;
  envoy_dynamic_module_type_http_filter_module_ptr in_module_filter_ = nullptr;
  Stats::SymbolTable& symbol_table_;
  uint32_t worker_index_ = 0;
  // Tracks whether addDownstreamWatermarkCallbacks() has been invoked on decoder_callbacks_.
  // Also gates the paired remove in onDestroy(), because removeDownstreamWatermarkCallbacks()
  // asserts that the callback was previously added.
  bool downstream_watermark_callbacks_registered_ = false;
  UpstreamWatermarkCallbacksImpl upstream_watermark_callbacks_{*this};
  // Tracks whether addUpstreamWatermarkCallbacks() has been invoked on decoder_callbacks_, for the
  // same reason as downstream_watermark_callbacks_registered_.
  bool upstream_watermark_callbacks_registered_ = false;

  // Worker dispatcher published at callback-init, cleared on destroy. Read via `dispatcher()`.
  std::atomic<Event::Dispatcher*> cached_dispatcher_{nullptr};

  // Shared with the schedulers of this filter. Created when the module creates the first scheduler,
  // initialized once the decoder callbacks are set, and cleared at the start of the teardown.
  DynamicModuleSchedulerTargetSharedPtr<DynamicModuleHttpFilter> scheduler_target_;

  /**
   * This implementation of the AsyncClient::Callbacks is used to handle the response from the HTTP
   * callout from the parent HTTP filter.
   */
  class HttpCalloutCallback : public Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(DynamicModuleHttpFilter& filter, uint64_t id)
        : filter_(filter), callout_id_(id) {}
    ~HttpCalloutCallback() override = default;

    void onSuccess(const AsyncClient::Request& request, ResponseMessagePtr&& response) override;
    void onFailure(const AsyncClient::Request& request,
                   Http::AsyncClient::FailureReason reason) override;
    void onBeforeFinalizeUpstreamSpan(Envoy::Tracing::Span&,
                                      const Http::ResponseHeaderMap*) override {};
    // This is the request object that is used to send the HTTP callout. It is used to cancel the
    // callout if the filter is destroyed before the callout is completed.
    Http::AsyncClient::Request* request_ = nullptr;

  private:
    DynamicModuleHttpFilter& filter_;
    const uint64_t callout_id_{};
  };

  /**
   * This implementation of the AsyncClient::StreamCallbacks is used to handle the streaming
   * response from the HTTP streamable callout from the parent HTTP filter.
   */
  class HttpStreamCalloutCallback : public Http::AsyncClient::StreamCallbacks,
                                    public Event::DeferredDeletable {
  public:
    HttpStreamCalloutCallback(DynamicModuleHttpFilter& filter, uint64_t callout_id)
        : callout_id_(callout_id), filter_(filter) {}
    ~HttpStreamCalloutCallback() override = default;

    // AsyncClient::StreamCallbacks
    void onHeaders(ResponseHeaderMapPtr&& headers, bool end_stream) override;
    void onData(Buffer::Instance& data, bool end_stream) override;
    void onTrailers(ResponseTrailerMapPtr&& trailers) override;
    void onComplete() override;
    void onReset() override;

    // This is the stream object that is used to send the streaming HTTP callout. It is used to
    // reset the callout if the filter is destroyed before the callout is completed or if the
    // module requests it.
    Http::AsyncClient::Stream* stream_ = nullptr;

    // Store the request message to keep headers alive, since AsyncStream stores a pointer to them.
    Http::RequestMessagePtr request_message_ = nullptr;

    // Store the request trailers to keep them alive, since AsyncStream stores a pointer to them.
    Http::RequestTrailerMapPtr request_trailers_ = nullptr;

    // Store this as void* so it can be passed directly to the module without casting.
    const uint64_t callout_id_{};

    // Track if this callback has already been cleaned up to avoid double cleanup.
    bool cleaned_up_ = false;

    // Set when the module resets the stream.
    bool reset_by_module_ = false;

  private:
    DynamicModuleHttpFilter& filter_;
  };

  uint64_t getNextCalloutId() { return next_callout_id_++; }

  uint64_t next_callout_id_ = 1; // 0 is reserved as an invalid id.

  absl::flat_hash_map<uint64_t, std::unique_ptr<DynamicModuleHttpFilter::HttpCalloutCallback>>
      http_callouts_;
  // Unlike http_callouts_, we don't use an id-based map because the stream pointer itself is the
  // unique identifier. We store the callback objects here to manage their lifetime.
  absl::flat_hash_map<uint64_t, std::unique_ptr<DynamicModuleHttpFilter::HttpStreamCalloutCallback>>
      http_stream_callouts_;

  // Socket options storage for HTTP filters.
  struct StoredSocketOption {
    int64_t level;
    int64_t name;
    envoy_dynamic_module_type_socket_option_state state;
    envoy_dynamic_module_type_socket_direction direction;
    bool is_int;
    int64_t int_value;
    std::string byte_value;
  };

  // A deque keeps element addresses stable as options are appended, so a byte value view handed to
  // a module stays valid until the filter is destroyed as the ABI promises.
  std::deque<StoredSocketOption> socket_options_;

public:
  /**
   * Store an integer socket option for the current stream and Surface it back to modules.
   */
  void storeSocketOptionInt(int64_t level, int64_t name,
                            envoy_dynamic_module_type_socket_option_state state,
                            envoy_dynamic_module_type_socket_direction direction, int64_t value);

  /**
   * Store a bytes socket option for the current stream and Surface it back to modules.
   */
  void storeSocketOptionBytes(int64_t level, int64_t name,
                              envoy_dynamic_module_type_socket_option_state state,
                              envoy_dynamic_module_type_socket_direction direction,
                              absl::string_view value);

  /**
   * Retrieve an integer socket option by level/name/state/direction.
   */
  bool tryGetSocketOptionInt(int64_t level, int64_t name,
                             envoy_dynamic_module_type_socket_option_state state,
                             envoy_dynamic_module_type_socket_direction direction,
                             int64_t& value_out) const;

  /**
   * Retrieve a bytes socket option by level/name/state/direction.
   */
  bool tryGetSocketOptionBytes(int64_t level, int64_t name,
                               envoy_dynamic_module_type_socket_option_state state,
                               envoy_dynamic_module_type_socket_direction direction,
                               absl::string_view& value_out) const;
};

using DynamicModuleHttpFilterSharedPtr = std::shared_ptr<DynamicModuleHttpFilter>;
using DynamicModuleHttpFilterWeakPtr = std::weak_ptr<DynamicModuleHttpFilter>;

/**
 * This class is used to schedule a HTTP filter event hook from a different thread
 * than the one it was assigned to. This is created via
 * envoy_dynamic_module_callback_http_filter_scheduler_new and deleted via
 * envoy_dynamic_module_callback_http_filter_scheduler_delete.
 */
using DynamicModuleHttpFilterScheduler = DynamicModuleScheduler<DynamicModuleHttpFilter>;

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
