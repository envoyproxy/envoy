#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/common/random_generator.h"
#include "envoy/common/scope_tracker.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/typed_metadata.h"
#include "envoy/event/dispatcher.h"
#include "envoy/http/async_client.h"
#include "envoy/http/codec.h"
#include "envoy/http/context.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/http/message.h"
#include "envoy/router/context.h"
#include "envoy/router/router.h"
#include "envoy/router/router_ratelimit.h"
#include "envoy/router/shadow_writer.h"
#include "envoy/server/filter_config.h"
#include "envoy/ssl/connection.h"
#include "envoy/tracing/tracer.h"
#include "envoy/type/v3/percent.pb.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/assert.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/linked_object.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/null_route_impl.h"
#include "source/common/local_reply/local_reply.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/router.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/common/upstream/retry_factory.h"
#include "source/extensions/early_data/default_early_data_policy.h"

namespace Envoy {
namespace Http {
namespace {
// Limit the size of buffer for data used for retries.
// This is currently fixed to 64KB.
constexpr uint64_t kDefaultDecoderBufferLimit = 1 << 16;
// Response buffer limit 32MB.
constexpr uint64_t kBufferLimitForResponse = 32 * 1024 * 1024;
} // namespace

class AsyncStreamImpl;
class AsyncRequestSharedImpl;

class AsyncClientImpl final : public AsyncClient {
public:
  AsyncClientImpl(Upstream::ClusterInfoConstSharedPtr cluster, Event::Dispatcher& dispatcher,
                  Router::FilterConfigSharedPtr config);
  ~AsyncClientImpl() override;

  // Http::AsyncClient
  Request* send(RequestMessagePtr&& request, Callbacks& callbacks,
                const AsyncClient::RequestOptions& options) override;
  Stream* start(StreamCallbacks& callbacks, const AsyncClient::StreamOptions& options) override;
  OngoingRequest* startRequest(RequestHeaderMapPtr&& request_headers, Callbacks& callbacks,
                               const AsyncClient::RequestOptions& options) override;
  Server::Configuration::CommonFactoryContext& factory_context_;
  Upstream::ClusterInfoConstSharedPtr cluster_;
  Event::Dispatcher& dispatcher() override { return dispatcher_; }
  static const absl::string_view ResponseBufferLimit;

private:
  template <typename T> T* internalStartRequest(T* async_request);
  const Router::FilterConfigSharedPtr config_;
  Event::Dispatcher& dispatcher_;
  std::list<std::unique_ptr<AsyncStreamImpl>> active_streams_;
  const LocalReply::LocalReplyPtr local_reply_;

  friend class AsyncStreamImpl;
  friend class AsyncRequestSharedImpl;
};

/**
 * Implementation of AsyncRequest. This implementation is capable of sending HTTP requests to a
 * ConnectionPool asynchronously.
 */
class AsyncStreamImpl : public virtual AsyncClient::Stream,
                        public StreamDecoderFilterCallbacks,
                        public Event::DeferredDeletable,
                        public Logger::Loggable<Logger::Id::http>,
                        public LinkedObject<AsyncStreamImpl>,
                        public ScopeTrackedObject {
public:
  static absl::StatusOr<std::unique_ptr<AsyncStreamImpl>>
  create(AsyncClientImpl& parent, AsyncClient::StreamCallbacks& callbacks,
         const AsyncClient::StreamOptions& options) {
    absl::Status creation_status = absl::OkStatus();
    std::unique_ptr<AsyncStreamImpl> stream = std::unique_ptr<AsyncStreamImpl>(
        new AsyncStreamImpl(parent, callbacks, options, creation_status));
    RETURN_IF_NOT_OK(creation_status);
    return stream;
  }

  ~AsyncStreamImpl() override {
    routerDestroy();
    // UpstreamRequest::cleanUp() is guaranteed to reset the high watermark calls.
    ENVOY_BUG(high_watermark_calls_ == 0, "Excess high watermark calls after async stream ended.");
    if (destructor_callback_.has_value()) {
      (*destructor_callback_)();
    }
  }

  void setDestructorCallback(AsyncClient::StreamDestructorCallbacks callback) override {
    ASSERT(!destructor_callback_);
    destructor_callback_.emplace(callback);
  }

  void removeDestructorCallback() override {
    ASSERT(destructor_callback_);
    destructor_callback_.reset();
  }

  void setWatermarkCallbacks(Http::SidestreamWatermarkCallbacks& callbacks) override {
    ENVOY_BUG(!watermark_callbacks_, "Watermark callbacks should not already be registered!");
    watermark_callbacks_.emplace(callbacks);
    for (uint32_t i = 0; i < high_watermark_calls_; ++i) {
      watermark_callbacks_->onSidestreamAboveHighWatermark();
    }
  }

  void removeWatermarkCallbacks() override {
    ENVOY_BUG(watermark_callbacks_, "Watermark callbacks should already be registered!");
    for (uint32_t i = 0; i < high_watermark_calls_; ++i) {
      watermark_callbacks_->onSidestreamBelowLowWatermark();
    }

    if (downstream_watermark_callbacks_ != nullptr) {
      watermark_callbacks_->removeDownstreamWatermarkCallbacks(*downstream_watermark_callbacks_);
      downstream_watermark_callbacks_ = nullptr;
    }
    watermark_callbacks_.reset();
  }

  // Http::AsyncClient::Stream
  void sendHeaders(RequestHeaderMap& headers, bool end_stream) override;
  void sendData(Buffer::Instance& data, bool end_stream) override;
  void sendTrailers(RequestTrailerMap& trailers) override;
  void reset() override;
  bool isAboveWriteBufferHighWatermark() const override { return high_watermark_calls_ > 0; }
  const StreamInfo::StreamInfo& streamInfo() const override { return stream_info_; }
  StreamInfo::StreamInfoImpl& streamInfo() override { return stream_info_; }

protected:
  AsyncStreamImpl(AsyncClientImpl& parent, AsyncClient::StreamCallbacks& callbacks,
                  const AsyncClient::StreamOptions& options, absl::Status& creation_status);

  bool remoteClosed() { return remote_closed_; }
  void closeLocal(bool end_stream);

  AsyncClientImpl& parent_;
  // Callback to listen for stream destruction.
  std::optional<AsyncClient::StreamDestructorCallbacks> destructor_callback_;
  // Callback to listen for low/high/overflow watermark events.
  OptRef<SidestreamWatermarkCallbacks> watermark_callbacks_;
  bool complete_{};
  const bool discard_response_body_;
  std::optional<uint64_t> buffer_limit_{std::nullopt};

private:
  void cleanup();
  void closeRemote(bool end_stream);
  bool complete() { return local_closed_ && remote_closed_; }
  void routerDestroy();

  // Http::StreamDecoderFilterCallbacks
  OptRef<const Network::Connection> connection() override { return {}; }
  Event::Dispatcher& dispatcher() override { return parent_.dispatcher_; }
  void resetStream(Http::StreamResetReason reset_reason = Http::StreamResetReason::LocalReset,
                   absl::string_view transport_failure_reason = "") override;
  OptRef<const Router::Route> route() override { return makeOptRefFromPtr(route_.get()); }
  Router::RouteConstSharedPtr routeSharedPtr() override { return route_; }
  OptRef<const Upstream::ClusterInfo> clusterInfo() override {
    return makeOptRefFromPtr(parent_.cluster_.get());
  }
  Upstream::ClusterInfoConstSharedPtr clusterInfoSharedPtr() override { return parent_.cluster_; }
  uint64_t streamId() const override { return stream_id_; }
  // TODO(kbaichoo): Plumb account from owning request filter.
  Buffer::BufferMemoryAccountSharedPtr account() const override { return account_; }
  Tracing::Span& activeSpan() override { return active_span_; }
  OptRef<const Tracing::Config> tracingConfig() const override {
    return makeOptRef<const Tracing::Config>(tracing_config_);
  }
  void continueDecoding() override;
  RequestTrailerMap& addDecodedTrailers() override { PANIC("not implemented"); }
  void addDecodedData(Buffer::Instance& data, bool) override {
    // This will only be used by internal router filter for buffering for retries.

    // If the buffer limit is reached, the router filter will ignore the retry and the following
    // data will not be buffered. So, we don't need to check the buffer limit here because the
    // router filter already did that.
    if (buffered_body_ == nullptr) {
      buffered_body_ = std::make_unique<Buffer::OwnedImpl>();
    }
    buffered_body_->move(data);
  }
  MetadataMapVector& addDecodedMetadata() override { PANIC("not implemented"); }
  void injectDecodedDataToFilterChain(Buffer::Instance&, bool) override {}
  void injectDecodedHeadersToFilterChain(bool) override {}
  const Buffer::Instance* decodingBuffer() override { return buffered_body_.get(); }
  void modifyDecodingBuffer(std::function<void(Buffer::Instance&)>) override {}
  void sendLocalReply(Code code, absl::string_view body,
                      std::function<void(ResponseHeaderMap& headers)> modify_headers,
                      const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                      absl::string_view details) override;
  // The async client won't pause if sending 1xx headers so simply swallow any.
  void encode1xxHeaders(ResponseHeaderMapPtr&&) override {}
  void encodeHeaders(ResponseHeaderMapPtr&& headers, bool end_stream,
                     absl::string_view details) override;
  void encodeData(Buffer::Instance& data, bool end_stream) override;
  void encodeTrailers(ResponseTrailerMapPtr&& trailers) override;
  void encodeMetadata(MetadataMapPtr&&) override {}
  void onDecoderFilterAboveWriteBufferHighWatermark() override {
    ++high_watermark_calls_;
    if (watermark_callbacks_.has_value()) {
      watermark_callbacks_->onSidestreamAboveHighWatermark();
    }
  }
  void onDecoderFilterBelowWriteBufferLowWatermark() override {
    ASSERT(high_watermark_calls_ != 0);
    --high_watermark_calls_;
    if (watermark_callbacks_.has_value()) {
      watermark_callbacks_->onSidestreamBelowLowWatermark();
    }
  }
  void addDownstreamWatermarkCallbacks(DownstreamWatermarkCallbacks& callbacks) override {
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.async_client_downstream_flow_control2")) {
      if (watermark_callbacks_.has_value()) {
        ASSERT(downstream_watermark_callbacks_ == nullptr);
        downstream_watermark_callbacks_ = &callbacks;
        watermark_callbacks_->addDownstreamWatermarkCallbacks(callbacks);
      }
    }
  }
  void removeDownstreamWatermarkCallbacks(DownstreamWatermarkCallbacks& callbacks) override {
    if (downstream_watermark_callbacks_ != nullptr) {
      ASSERT(downstream_watermark_callbacks_ == &callbacks);
      downstream_watermark_callbacks_ = nullptr;
      if (watermark_callbacks_.has_value()) {
        watermark_callbacks_->removeDownstreamWatermarkCallbacks(callbacks);
      }
    }
  }

  void addSidestreamWatermarkCallbacks(DownstreamWatermarkCallbacks&) override {}
  void removeSidestreamWatermarkCallbacks(DownstreamWatermarkCallbacks&) override {}
  bool downstreamAboveHighWatermark() const override { return false; }
  void addUpstreamWatermarkCallbacks(UpstreamWatermarkCallbacks&) override {}
  void removeUpstreamWatermarkCallbacks(UpstreamWatermarkCallbacks&) override {}
  void sendGoAwayAndClose(bool graceful [[maybe_unused]] = false) override {}

  void setBufferLimit(uint64_t) override {
    IS_ENVOY_BUG("decoder buffer limits should not be overridden on async streams.");
  }
  uint64_t bufferLimit() override { return buffer_limit_.value_or(kDefaultDecoderBufferLimit); }
  bool recreateStream(const ResponseHeaderMap*) override { return false; }
  const ScopeTrackedObject& scope() override { return *this; }
  void restoreContextOnContinue(ScopeTrackedObjectStack& tracked_object_stack) override {
    tracked_object_stack.add(*this);
  }
  void addUpstreamSocketOptions(const Network::Socket::OptionsSharedPtr&) override {}
  Network::Socket::OptionsSharedPtr getUpstreamSocketOptions() const override { return {}; }
  const Router::RouteSpecificFilterConfig* mostSpecificPerFilterConfig() const override {
    return nullptr;
  }
  Router::RouteSpecificFilterConfigs perFilterConfigs() const override { return {}; }
  Http1StreamEncoderOptionsOptRef http1StreamEncoderOptions() override { return {}; }
  OptRef<DownstreamStreamFilterCallbacks> downstreamCallbacks() override { return {}; }
  OptRef<UpstreamStreamFilterCallbacks> upstreamCallbacks() override { return {}; }
  void resetIdleTimer() override {}
  void setUpstreamOverrideHost(Upstream::LoadBalancerContext::OverrideHost host) override {
    upstream_override_host_ = std::move(host);
  }
  OptRef<const Upstream::LoadBalancerContext::OverrideHost> upstreamOverrideHost() const override {
    if (upstream_override_host_.host.empty()) {
      return {};
    }
    return upstream_override_host_;
  }
  bool shouldLoadShed() const override { return false; }
  absl::string_view filterConfigName() const override { return ""; }
  RequestHeaderMapOptRef requestHeaders() override { return makeOptRefFromPtr(request_headers_); }
  RequestTrailerMapOptRef requestTrailers() override {
    return makeOptRefFromPtr(request_trailers_);
  }
  ResponseHeaderMapOptRef informationalHeaders() override { return {}; }
  ResponseHeaderMapOptRef responseHeaders() override { return {}; }
  ResponseTrailerMapOptRef responseTrailers() override { return {}; }

  // ScopeTrackedObject
  void dumpState(std::ostream& os, int indent_level) const override {
    const char* spaces = spacesForLevel(indent_level);
    os << spaces << "AsyncClient " << this << DUMP_MEMBER(stream_id_) << "\n";
    DUMP_DETAILS(&stream_info_);
  }

  // AsyncStream only gets 1 set of downstream watermark callbacks.
  DownstreamWatermarkCallbacks* downstream_watermark_callbacks_ = nullptr;
  AsyncClient::StreamCallbacks& stream_callbacks_;
  const uint64_t stream_id_;
  Router::ProdFilter router_;
  StreamInfo::StreamInfoImpl stream_info_;
  Tracing::NullSpan active_span_;
  const Tracing::Config& tracing_config_;
  const LocalReply::LocalReply& local_reply_;
  Router::RouteConstSharedPtr parent_route_;
  std::shared_ptr<NullRouteImpl> route_;
  uint32_t high_watermark_calls_{};
  bool local_closed_{};
  bool remote_closed_{};
  Buffer::InstancePtr buffered_body_;
  Buffer::BufferMemoryAccountSharedPtr account_{nullptr};
  RequestHeaderMap* request_headers_{};
  RequestTrailerMap* request_trailers_{};
  bool encoded_response_headers_{};
  bool is_grpc_request_{};
  bool is_head_request_{false};
  bool send_xff_{true};
  bool send_internal_{true};
  bool router_destroyed_{false};

  // Request data and trailers sent while the router stops on the request headers to await an
  // asynchronous host selection. The connection manager holds them in that case, and this stream
  // replays them when the router calls its continueDecoding() once the host is selected. A retry's
  // host selection does not stop the router, so data sent then goes to the router, which buffers it
  // for the retry.
  const bool buffer_until_host_selected_{Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.async_client_buffer_until_host_selected")};
  bool router_stopped_on_headers_{};
  // The held data. It points at pending_request_body_, or at the stream's own decoding buffer when
  // the caller sends that buffer, as AsyncRequestImpl does with its request body. That buffer is
  // the router's retry buffer, so it is held in place rather than moved out.
  Buffer::Instance* pending_request_data_{};
  Buffer::InstancePtr pending_request_body_;
  bool pending_request_end_stream_{};
  bool pending_request_trailers_{};

  // Upstream override host for bypassing load balancer selection
  Upstream::LoadBalancerContext::OverrideHost upstream_override_host_;

  friend class AsyncClientImpl;
  friend class AsyncClientImplUnitTest;
};

class AsyncRequestSharedImpl : public virtual AsyncClient::Request,
                               protected AsyncStreamImpl,
                               protected AsyncClient::StreamCallbacks {
public:
  void cancel() final;
  OptRef<AsyncClient::RequestContext> context() const final {
    return makeOptRefFromPtr(context_.get());
  }

protected:
  AsyncRequestSharedImpl(AsyncClientImpl& parent, AsyncClient::Callbacks& callbacks,
                         const AsyncClient::RequestOptions& options, absl::Status& creation_status);
  void onHeaders(ResponseHeaderMapPtr&& headers, bool end_stream) final;
  void onData(Buffer::Instance& data, bool end_stream) final;
  void onTrailers(ResponseTrailerMapPtr&& trailers) final;
  void onComplete() final;
  void onReset() final;

  AsyncClient::Callbacks& callbacks_;
  const AsyncClient::RequestContextSharedPtr context_;
  Tracing::SpanPtr child_span_;
  std::unique_ptr<ResponseMessageImpl> response_;
  bool cancelled_{};
  bool response_buffer_overlimit_{};
  const uint64_t response_buffer_limit_;
};

class AsyncOngoingRequestImpl final : public AsyncClient::OngoingRequest,
                                      public AsyncRequestSharedImpl {
public:
  static AsyncOngoingRequestImpl* create(RequestHeaderMapPtr&& request_headers,
                                         AsyncClientImpl& parent, AsyncClient::Callbacks& callbacks,
                                         const AsyncClient::RequestOptions& options) {
    absl::Status creation_status = absl::OkStatus();
    auto* ret = new AsyncOngoingRequestImpl(std::move(request_headers), parent, callbacks, options,
                                            creation_status);
    if (!creation_status.ok()) {
      delete ret;
      return nullptr;
    }
    return ret;
  }
  void captureAndSendTrailers(RequestTrailerMapPtr&& trailers) override {
    request_trailers_ = std::move(trailers);
    sendTrailers(*request_trailers_);
  }

private:
  AsyncOngoingRequestImpl(RequestHeaderMapPtr&& request_headers, AsyncClientImpl& parent,
                          AsyncClient::Callbacks& callbacks,
                          const AsyncClient::RequestOptions& options, absl::Status& creation_status)
      : AsyncRequestSharedImpl(parent, callbacks, options, creation_status),
        request_headers_(std::move(request_headers)) {
    ASSERT(request_headers_);
  }
  void initialize();

  RequestHeaderMapPtr request_headers_;
  RequestTrailerMapPtr request_trailers_;

  friend class AsyncClientImpl;
};

class AsyncRequestImpl final : public AsyncRequestSharedImpl {
public:
  static AsyncRequestImpl* create(RequestMessagePtr&& request, AsyncClientImpl& parent,
                                  AsyncClient::Callbacks& callbacks,
                                  const AsyncClient::RequestOptions& options) {
    absl::Status creation_status = absl::OkStatus();
    auto* ret =
        new AsyncRequestImpl(std::move(request), parent, callbacks, options, creation_status);
    if (!creation_status.ok()) {
      delete ret;
      return nullptr;
    }
    return ret;
  }

private:
  AsyncRequestImpl(RequestMessagePtr&& request, AsyncClientImpl& parent,
                   AsyncClient::Callbacks& callbacks, const AsyncClient::RequestOptions& options,
                   absl::Status& creation_status)
      : AsyncRequestSharedImpl(parent, callbacks, options, creation_status),
        request_(std::move(request)) {}

  void initialize();

  // Http::StreamDecoderFilterCallbacks
  void addDecodedData(Buffer::Instance&, bool) override {
    // This will only be used by internal router filter for buffering for retries.
    // But for AsyncRequest that all data is already buffered in request message
    // and do not need to buffer again.
  }
  const Buffer::Instance* decodingBuffer() override { return &request_->body(); }
  uint64_t bufferLimit() override {
    // 0 means no limit because the whole body is already buffered in request message.
    return 0;
  }

  RequestMessagePtr request_;

  friend class AsyncClientImpl;
};

} // namespace Http
} // namespace Envoy
