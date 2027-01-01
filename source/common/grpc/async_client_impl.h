#pragma once

#include <memory>

#include "envoy/common/optref.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/grpc/async_client.h"
#include "envoy/stream_info/stream_info.h"

#include "source/common/common/linked_object.h"
#include "source/common/grpc/codec.h"
#include "source/common/grpc/typed_async_client.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/router/header_parser.h"

namespace Envoy {
namespace Grpc {

class AsyncRequestImpl;

class AsyncStreamImpl;
using AsyncStreamImplPtr = std::unique_ptr<AsyncStreamImpl>;

class AsyncClientImpl final : public RawAsyncClient {
public:
  static absl::StatusOr<std::unique_ptr<AsyncClientImpl>>
  create(const envoy::config::core::v3::GrpcService& config,
         Server::Configuration::CommonFactoryContext& context);
  ~AsyncClientImpl() override;

  // Grpc::AsyncClient
  AsyncRequest* sendRaw(absl::string_view service_full_name, absl::string_view method_name,
                        Buffer::InstancePtr&& request, RawAsyncRequestCallbacks& callbacks,
                        Tracing::Span& parent_span,
                        const Http::AsyncClient::RequestOptions& options) override;
  RawAsyncStream* startRaw(absl::string_view service_full_name, absl::string_view method_name,
                           RawAsyncStreamCallbacks& callbacks,
                           const Http::AsyncClient::StreamOptions& options) override;
  absl::string_view destination() override { return remote_cluster_name_; }

  const Router::RetryPolicyConstSharedPtr& retryPolicy() { return retry_policy_; }

protected:
  AsyncClientImpl(const envoy::config::core::v3::GrpcService& config,
                  Server::Configuration::CommonFactoryContext& context,
                  absl::Status& creation_status);

private:
  const uint32_t max_recv_message_length_;
  const bool skip_envoy_headers_;
  const std::optional<uint32_t> per_stream_buffer_limit_bytes_;
  Upstream::ClusterManager& cm_;
  const std::string remote_cluster_name_;
  // The host header value in the http transport.
  const std::string host_name_;
  std::list<AsyncStreamImplPtr> active_streams_;
  TimeSource& time_source_;
  Router::HeaderParserPtr metadata_parser_;
  // Default per service retry policy.
  Router::RetryPolicyConstSharedPtr retry_policy_;

  friend class AsyncRequestImpl;
  friend class AsyncStreamImpl;
};

class AsyncStreamImpl : public RawAsyncStream,
                        Http::AsyncClient::StreamCallbacks,
                        public Event::DeferredDeletable,
                        public LinkedObject<AsyncStreamImpl> {
public:
  AsyncStreamImpl(AsyncClientImpl& parent, absl::string_view service_full_name,
                  absl::string_view method_name, RawAsyncStreamCallbacks& callbacks,
                  const Http::AsyncClient::StreamOptions& options);
  ~AsyncStreamImpl() override;

  virtual void initialize(bool buffer_body_for_retry);

  // Http::AsyncClient::StreamCallbacks
  void onHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) override;
  void onData(Buffer::Instance& data, bool end_stream) override;
  void onTrailers(Http::ResponseTrailerMapPtr&& trailers) override;
  void onComplete() override;
  void onReset() override;
  void waitForRemoteCloseAndDelete() override;

  // Grpc::AsyncStream
  void sendMessageRaw(Buffer::InstancePtr&& request, bool end_stream) override;
  void closeStream() override;
  void resetStream() override;
  bool isAboveWriteBufferHighWatermark() const override {
    return stream_ && stream_->isAboveWriteBufferHighWatermark();
  }

  bool hasResetStream() const { return http_reset_; }
  const StreamInfo::StreamInfo& streamInfo() const override { return stream_->streamInfo(); }
  StreamInfo::StreamInfo& streamInfo() override { return stream_->streamInfo(); }

  void setWatermarkCallbacks(Http::SidestreamWatermarkCallbacks& callbacks) override {
    options_.sidestream_watermark_callbacks = &callbacks;
    stream_->setWatermarkCallbacks(callbacks);
  }

  void removeWatermarkCallbacks() override {
    if (options_.sidestream_watermark_callbacks != nullptr) {
      options_.sidestream_watermark_callbacks = nullptr;
      if (stream_ != nullptr) {
        stream_->removeWatermarkCallbacks();
      }
    }
  }

protected:
  // Returns the active tracing span for injectContext() in initialize(). AsyncRequestImpl owns a
  // separate current_span_ shadowing AsyncStreamImpl::current_span_, so this hook ensures unary
  // requests inject their request span once in initialize() instead of duplicating injectContext()
  // in onCreateInitialMetadata(). Note: notifyRemoteClose() and closeStream() intentionally
  // continue using AsyncStreamImpl::current_span_ (a NullSpan for AsyncRequestImpl) because
  // AsyncRequestImpl::onRemoteClose() and cancel() tag and finish its own current_span_ directly.
  virtual Tracing::Span& activeSpan() { return *current_span_; }

  Upstream::ClusterInfoConstSharedPtr cluster_info_;

private:
  void streamError(Status::GrpcStatus grpc_status, const std::string& message);
  void streamError(Status::GrpcStatus grpc_status) { streamError(grpc_status, EMPTY_STRING); }

  void cleanup();
  void trailerResponse(std::optional<Status::GrpcStatus> grpc_status,
                       const std::string& grpc_message);

  // Deliver notification and update span when the connection closes.
  void notifyRemoteClose(Grpc::Status::GrpcStatus status, const std::string& message);
  bool checkWaitingToDeletedOnRemoteClose();

protected:
  Event::Dispatcher* dispatcher_{};
  Http::RequestMessagePtr headers_message_;
  AsyncClientImpl& parent_;
  std::string service_full_name_;
  std::string method_name_;
  Tracing::SpanPtr current_span_;

  // Optional reference to the stream callbacks. This is reset once the stream is cleaned up or the
  // owner detaches via waitForRemoteCloseAndDelete(), after which no further callbacks may be
  // invoked. All call sites must check has_value() before invoking.
  OptRef<RawAsyncStreamCallbacks> callbacks_;
  Http::AsyncClient::StreamOptions options_;
  bool http_reset_{};
  bool waiting_to_delete_on_remote_close_{};
  bool span_finished_{};
  Http::AsyncClient::Stream* stream_{};
  Decoder decoder_;
  // This is a member to avoid reallocation on every onData().
  std::vector<Frame> decoded_frames_;
  Event::TimerPtr remote_close_timer_;

  friend class AsyncClientImpl;
};

class AsyncRequestImpl : public AsyncRequest, public AsyncStreamImpl, RawAsyncStreamCallbacks {
public:
  AsyncRequestImpl(AsyncClientImpl& parent, absl::string_view service_full_name,
                   absl::string_view method_name, Buffer::InstancePtr&& request,
                   RawAsyncRequestCallbacks& callbacks, Tracing::Span& parent_span,
                   const Http::AsyncClient::RequestOptions& options);

  void initialize(bool buffer_body_for_retry) override;

  // Grpc::AsyncRequest
  void cancel() override;
  const StreamInfo::StreamInfo& streamInfo() const override;
  void detach() override;

private:
  using AsyncStreamImpl::streamInfo;
  // Overrides AsyncStreamImpl::activeSpan() to return AsyncRequestImpl's shadowing current_span_.
  Tracing::Span& activeSpan() override { return *current_span_; }
  // Grpc::AsyncStreamCallbacks
  void onCreateInitialMetadata(Http::RequestHeaderMap& metadata) override;
  void onReceiveInitialMetadata(Http::ResponseHeaderMapPtr&&) override;
  bool onReceiveMessageRaw(Buffer::InstancePtr&& response) override;
  void onReceiveTrailingMetadata(Http::ResponseTrailerMapPtr&&) override;
  void onRemoteClose(Grpc::Status::GrpcStatus status, const std::string& message) override;

  Buffer::InstancePtr request_;
  RawAsyncRequestCallbacks& callbacks_;
  Tracing::SpanPtr current_span_;
  Buffer::InstancePtr response_;
};

} // namespace Grpc
} // namespace Envoy
