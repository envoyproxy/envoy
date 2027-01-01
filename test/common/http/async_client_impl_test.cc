#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/http/context_impl.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/router.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "test/common/http/common.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/common.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/logging.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::AnyNumber;
using testing::Eq;
using testing::InSequence;
using testing::NiceMock;
using ::testing::Not;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

namespace Envoy {
namespace Http {
namespace {

class AsyncClientImplTest : public testing::Test {
public:
  AsyncClientImplTest()
      : http_context_(stats_store_.symbolTable()), router_context_(stats_store_.symbolTable()),
        router_config_(std::make_shared<Router::FilterConfig>(
            factory_context_, *stats_store_.rootScope(), http_context_.asyncClientStatPrefix(),
            *stats_store_.rootScope(), cm_, factory_context_.runtime(),
            factory_context_.api().randomGenerator(),
            Router::ShadowWriterPtr{new NiceMock<Router::MockShadowWriter>()}, true, false, false,
            false, false, false, false, Protobuf::RepeatedPtrField<std::string>{},
            dispatcher_.timeSource(), http_context_, router_context_)),
        client_(cm_.thread_local_cluster_.cluster_.info_, dispatcher_, router_config_) {
    message_->headers().setMethod("GET");
    message_->headers().setHost("host");
    message_->headers().setPath("/");
    ON_CALL(*cm_.thread_local_cluster_.conn_pool_.host_, locality())
        .WillByDefault(ReturnRef(envoy::config::core::v3::Locality().default_instance()));
    cm_.initializeThreadLocalClusters({"fake_cluster"});
    HttpTestUtility::addDefaultHeaders(headers_);
    ON_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillByDefault([this] {
      return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
    });
  }

  virtual void expectSuccess(AsyncClient::Request* sent_request, uint64_t code) {
    EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
    EXPECT_CALL(callbacks_, onSuccess_(_, _))
        .WillOnce([sent_request, code](const AsyncClient::Request& request,
                                       ResponseMessage* response) -> void {
          // Verify that callback is called with the same request handle as returned by
          // AsyncClient::send().
          EXPECT_EQ(sent_request, &request);
          EXPECT_EQ(code, Utility::getResponseStatus(response->headers()));
        });
  }

  void expectResponseHeaders(MockAsyncClientStreamCallbacks& callbacks, uint64_t code,
                             bool end_stream) {
    EXPECT_CALL(callbacks, onHeaders_(_, end_stream))
        .WillOnce([code](ResponseHeaderMap& headers, bool) -> void {
          EXPECT_EQ(std::to_string(code), headers.getStatusValue());
        });
  }

  TestRequestHeaderMapImpl headers_{};
  RequestMessagePtr message_{new RequestMessageImpl()};
  Stats::MockIsolatedStatsStore stats_store_;
  NiceMock<MockAsyncClientCallbacks> callbacks_;
  NiceMock<MockAsyncClientStreamCallbacks> stream_callbacks_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  NiceMock<Upstream::MockClusterManager>& cm_{factory_context_.cluster_manager_};
  NiceMock<MockRequestEncoder> stream_encoder_;
  ResponseDecoder* response_decoder_{};
  NiceMock<Event::MockTimer>* timer_;
  NiceMock<Event::MockDispatcher>& dispatcher_{factory_context_.dispatcher_};
  Http::ContextImpl http_context_;
  Router::ContextImpl router_context_;
  Router::FilterConfigSharedPtr router_config_;
  AsyncClientImpl client_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

class AsyncClientImplTracingTest : public AsyncClientImplTest {
public:
  AsyncClientImplTracingTest() {
    stream_info_.upstream_cluster_info_ = cm_.thread_local_cluster_.cluster_.info_;
  }

  Tracing::MockSpan parent_span_;
  const std::string child_span_name_{"Test Child Span Name"};

  void expectSuccess(AsyncClient::Request* sent_request, uint64_t code) override {
    EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _))
        .WillOnce([](Tracing::Span& span, const Http::ResponseHeaderMap* response_headers) {
          span.setTag("onBeforeFinalizeUpstreamSpan", "called");
          ASSERT_NE(nullptr, response_headers);
        });
    EXPECT_CALL(callbacks_, onSuccess_(_, _))
        .WillOnce([sent_request, code](const AsyncClient::Request& request,
                                       ResponseMessage* response) -> void {
          // Verify that callback is called with the same request handle as returned by
          // AsyncClient::send().
          EXPECT_EQ(sent_request, &request);
          EXPECT_EQ(code, Utility::getResponseStatus(response->headers()));
        });
  }
};

TEST_F(AsyncClientImplTest, BasicStream) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            // The backing object of 'decoder' should also implemented the
            // Router::UpstreamToDownstream.
            const auto* upstream_to_downstream =
                dynamic_cast<Router::UpstreamToDownstream*>(&decoder);
            EXPECT_NE(nullptr, upstream_to_downstream);
            // Ensure the route() is populated and valid.
            EXPECT_NE(nullptr, upstream_to_downstream->route().routeEntry());

            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());

  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  {
    // Senseless but improves coverage.
    Http::StreamDecoderFilterCallbacks* filter_callbacks =
        dynamic_cast<Http::AsyncStreamImpl*>(stream);
    filter_callbacks->continueDecoding(); // No-op.
    Buffer::OwnedImpl buffer;
    filter_callbacks->injectDecodedDataToFilterChain(buffer, true);   // No-op.
    filter_callbacks->injectDecodedHeadersToFilterChain(true);        // No-op.
    filter_callbacks->modifyDecodingBuffer([](Buffer::Instance&) {}); // No-op.
    filter_callbacks->encodeMetadata(nullptr);                        // No-op.
    EXPECT_EQ(false, filter_callbacks->recreateStream(nullptr));      // No-op.
    filter_callbacks->getUpstreamSocketOptions();                     // No-op.
    filter_callbacks->addUpstreamSocketOptions(nullptr);              // No-op.
    filter_callbacks->mostSpecificPerFilterConfig();                  // No-op.
    filter_callbacks->perFilterConfigs();                             // No-op.
    filter_callbacks->http1StreamEncoderOptions();                    // No-op.
    filter_callbacks->downstreamCallbacks();                          // No-op.
    filter_callbacks->upstreamCallbacks();                            // No-op.
    filter_callbacks->resetIdleTimer();                               // No-op.
    filter_callbacks->setUpstreamOverrideHost({});                    // No-op.
    filter_callbacks->filterConfigName();                             // No-op.
    filter_callbacks->informationalHeaders();                         // No-op.
    filter_callbacks->responseHeaders();                              // No-op.
    filter_callbacks->responseTrailers();                             // No-op.
  }

  response_decoder_->decode1xxHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "100"}}));
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTest, BasicStreamWithInternalHeadersDisabled) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            // The backing object of 'decoder' should also implemented the
            // Router::UpstreamToDownstream.
            const auto* upstream_to_downstream =
                dynamic_cast<Router::UpstreamToDownstream*>(&decoder);
            EXPECT_NE(nullptr, upstream_to_downstream);
            // Ensure the route() is populated and valid.
            EXPECT_NE(nullptr, upstream_to_downstream->route().routeEntry());

            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  // Create the headers without x-envoy-internal and x-forwarded-for.
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::StreamOptions option = AsyncClient::StreamOptions();
  // Set stream option to disable x-envoy-internal and x-forwarded-for headers.
  option.setSendInternal(false);
  option.setSendXff(false);
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, option);

  TestRequestHeaderMapImpl send_headers = headers;
  stream->sendHeaders(send_headers, false);
  stream->sendData(*body, true);

  response_decoder_->decode1xxHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "100"}}));
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
}

TEST_F(AsyncClientImplTest, Basic) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTest, NoResponseBodyBuffering) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  auto* request = client_.send(std::move(message_), callbacks_,
                               AsyncClient::RequestOptions().setDiscardResponseBody(true));
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onSuccess_(_, _))
      .WillOnce([](const AsyncClient::Request&, ResponseMessage* response) -> void {
        // Verify that there is zero response body.
        EXPECT_EQ(response->body().length(), 0);
      });
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTest, LargeResponseBody) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));
  ON_CALL(factory_context_.runtime_loader_.snapshot_,
          getInteger(AsyncClientImpl::ResponseBufferLimit, kBufferLimitForResponse))
      .WillByDefault(Return(100));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onFailure(_, AsyncClient::FailureReason::ExceedResponseBufferLimit));

  Buffer::InstancePtr large_body{new Buffer::OwnedImpl(std::string(100 + 1, 'a'))};
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(*large_body, true);
  EXPECT_EQ(large_body->length(), 0);
}

TEST_F(AsyncClientImplTest, LargeResponseBodyMultipleRead) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));
  ON_CALL(factory_context_.runtime_loader_.snapshot_,
          getInteger(AsyncClientImpl::ResponseBufferLimit, kBufferLimitForResponse))
      .WillByDefault(Return(100));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onFailure(_, AsyncClient::FailureReason::ExceedResponseBufferLimit));

  Buffer::InstancePtr large_body{new Buffer::OwnedImpl(std::string(50, 'a'))};
  Buffer::InstancePtr large_body_second{new Buffer::OwnedImpl(std::string(50, 'a'))};
  Buffer::InstancePtr large_body_third{new Buffer::OwnedImpl(std::string(2, 'a'))};
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(*large_body, false);
  response_decoder_->decodeData(*large_body_second, false);
  response_decoder_->decodeData(*large_body_third, true);
}

TEST_F(AsyncClientImplTest, BasicOngoingRequest) {
  auto headers = std::make_unique<TestRequestHeaderMapImpl>();
  HttpTestUtility::addDefaultHeaders(*headers);
  TestRequestHeaderMapImpl headers_copy = *headers;

  Buffer::OwnedImpl data("test data");
  const Buffer::OwnedImpl data_copy(data.toString());

  auto trailers = std::make_unique<TestRequestTrailerMapImpl>();
  trailers->addCopy("some", "trailer");
  const TestRequestTrailerMapImpl trailers_copy = *trailers;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  headers_copy.addCopy("x-envoy-internal", "true");
  headers_copy.addCopy("x-forwarded-for", "127.0.0.1");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers_copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data_copy), false));
  EXPECT_CALL(stream_encoder_, encodeTrailers(HeaderMapEqualRef(&trailers_copy)));

  AsyncClient::OngoingRequest* request =
      client_.startRequest(std::move(headers), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  request->sendData(data, false);
  request->captureAndSendTrailers(std::move(trailers));

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  Buffer::OwnedImpl response_data("test data");
  response_decoder_->decodeData(response_data, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTest, OngoingRequestWithWatermarking) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  auto headers = std::make_unique<TestRequestHeaderMapImpl>();
  HttpTestUtility::addDefaultHeaders(*headers);
  TestRequestHeaderMapImpl headers_copy = *headers;
  headers_copy.addCopy("x-envoy-internal", "true");
  headers_copy.addCopy("x-forwarded-for", "127.0.0.1");

  Buffer::OwnedImpl data("test data");
  const Buffer::OwnedImpl data_copy(data.toString());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            // Pretend like the connection is already backed up.
            dynamic_cast<MockStream&>(stream_encoder_.getStream()).runHighWatermarkCallbacks();
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers_copy), false));

  auto* request =
      client_.startRequest(std::move(headers), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  StrictMock<MockSidestreamWatermarkCallbacks> watermark_callbacks;

  // Registering a new watermark callback should note that the high watermark has already been hit.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  request->setWatermarkCallbacks(watermark_callbacks);

  // Upstream gets unblocked.
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());
  dynamic_cast<MockStream&>(stream_encoder_.getStream()).runLowWatermarkCallbacks();

  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data_copy), false));
  request->sendData(data, false);
  // Blocked again.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  dynamic_cast<MockStream&>(stream_encoder_.getStream()).runHighWatermarkCallbacks();

  // Clear the callback, which calls the low watermark function.
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());
  request->removeWatermarkCallbacks();
  // Add the callback back.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  request->setWatermarkCallbacks(watermark_callbacks);

  EXPECT_CALL(stream_encoder_, encodeData(BufferString(""), true));
  Buffer::OwnedImpl empty;
  request->sendData(empty, true);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  // On request end, we expect to run the low watermark callbacks. Downstream watermark callbacks
  // were never added because onPoolReady ran before setWatermarkCallbacks.
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());
  response_decoder_->decodeHeaders(std::move(response_headers), true);
}

TEST_F(AsyncClientImplTest, OngoingRequestWithWatermarkingAndReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  auto headers = std::make_unique<TestRequestHeaderMapImpl>();
  HttpTestUtility::addDefaultHeaders(*headers);
  TestRequestHeaderMapImpl headers_copy = *headers;
  headers_copy.addCopy("x-envoy-internal", "true");
  headers_copy.addCopy("x-forwarded-for", "127.0.0.1");

  Buffer::OwnedImpl data("test data");
  const Buffer::OwnedImpl data_copy(data.toString());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers_copy), false));

  auto* request =
      client_.startRequest(std::move(headers), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  StrictMock<MockSidestreamWatermarkCallbacks> watermark_callbacks;
  request->setWatermarkCallbacks(watermark_callbacks);

  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data_copy), false));
  request->sendData(data, false);
  // Upstream is blocked.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  dynamic_cast<MockStream&>(stream_encoder_.getStream()).runHighWatermarkCallbacks();

  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());
  expectSuccess(request, 503);
  stream_encoder_.getStream().resetStream(StreamResetReason::RemoteReset);
}

TEST_F(AsyncClientImplTest, OngoingRequestWithResetAfterCompletion) {
  auto headers = std::make_unique<TestRequestHeaderMapImpl>();
  HttpTestUtility::addDefaultHeaders(*headers);
  TestRequestHeaderMapImpl headers_copy = *headers;

  Buffer::OwnedImpl data("test data");
  const Buffer::OwnedImpl data_copy(data.toString());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  headers_copy.addCopy("x-envoy-internal", "true");
  headers_copy.addCopy("x-forwarded-for", "127.0.0.1");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers_copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data_copy), true));

  AsyncClient::OngoingRequest* request =
      client_.startRequest(std::move(headers), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  request->sendData(data, true);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), true);

  request->reset();
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTracingTest, Basic) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(parent_span_, spawnChild_(_, "async fake_cluster egress", _))
      .WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions().setParentSpan(parent_span_);
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("200")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, finishSpan());

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);

  EXPECT_TRUE(stats_store_.findCounterByString("http.async-client.rq_total").has_value());
}

TEST_F(AsyncClientImplTracingTest, BasicNamedChildSpan) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(parent_span_, spawnChild_(_, child_span_name_, _)).WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions()
                                            .setParentSpan(parent_span_)
                                            .setChildSpanName(child_span_name_)
                                            .setSampled(false);
  EXPECT_CALL(*child_span, setSampled(false));
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("200")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, finishSpan());

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTracingTest, BasicNamedChildSpanKeepParentSampling) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(parent_span_, spawnChild_(_, child_span_name_, _)).WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions()
                                            .setParentSpan(parent_span_)
                                            .setChildSpanName(child_span_name_)
                                            .setSampled(std::nullopt);
  EXPECT_CALL(*child_span, setSampled(_)).Times(0);
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("200")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, finishSpan());

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTest, BasicHashPolicy) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority, auto,
                    Upstream::LoadBalancerContext* context) {
        // this is the hash of :path header value "/"
        // the hash stability across releases is expected, so test the hash value directly here.
        EXPECT_EQ(16761507700594825962UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  AsyncClient::RequestOptions options;
  Protobuf::RepeatedPtrField<envoy::config::route::v3::RouteAction::HashPolicy> hash_policy;
  hash_policy.Add()->mutable_header()->set_header_name(":path");
  options.setHashPolicy(hash_policy);

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTest, WithoutMetadata) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));

  AsyncClient::RequestOptions options;
  envoy::config::core::v3::Metadata metadata;
  metadata.mutable_filter_metadata()->insert(
      {"fake_test_domain", MessageUtil::keyValueStruct("fake_test_key", "fake_test_value")});
  options.setMetadata(metadata);

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTest, WithMetadata) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_NE(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->metadataMatchCriteria()->metadataMatchCriteria().at(0)->name(),
                  "fake_test_key");
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));

  AsyncClient::RequestOptions options;
  envoy::config::core::v3::Metadata metadata;
  metadata.mutable_filter_metadata()->insert(
      {Envoy::Config::MetadataFilters::get().ENVOY_LB,
       MessageUtil::keyValueStruct("fake_test_key", "fake_test_value")});
  options.setMetadata(metadata);

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

class TestStateObject : public StreamInfo::FilterState::Object {
public:
  TestStateObject(std::string value) : value_(value) {}

  const std::string& value() const { return value_; }

private:
  std::string value_;
};

TEST_F(AsyncClientImplTest, WithFilterState) {
  message_->body().add("test-body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        StreamInfo::FilterStateSharedPtr filter_state = context->requestStreamInfo()->filterState();
        const TestStateObject* state =
            filter_state->getDataReadOnly<TestStateObject>("test-filter");
        EXPECT_NE(state, nullptr);
        EXPECT_EQ(state->value(), "stored-test-state");
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  TestRequestHeaderMapImpl copy(message_->headers());
  copy.addCopy("x-envoy-internal", "true");
  copy.addCopy("x-forwarded-for", "127.0.0.1");
  copy.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&copy), false));

  AsyncClient::RequestOptions options;
  auto state_object = std::make_shared<TestStateObject>("stored-test-state");
  auto filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::FilterChain);
  filter_state->setData("test-filter", state_object);
  options.setFilterState(filter_state);

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTest, Retry) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));
  RequestMessage* message_copy = message_.get();

  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  message_->headers().setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  // Expect retry and retry timer create.
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder_->decodeHeaders(std::move(response_headers), true);

  // Retry request.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_copy->headers()), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));
  timer_->invokeCallback();

  // Normal response.
  expectSuccess(request, 200);
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers2), true);
}

TEST_F(AsyncClientImplTest, RetryWithStream) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));

  headers.setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, {});
  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  // Expect retry and retry timer create.
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder_->decodeHeaders(std::move(response_headers), true);

  // Retry request.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));
  timer_->invokeCallback();

  // Normal response.
  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers2), true);
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, DataBufferForRetryOverflow) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));

  // Default buffer limit is 64KB, so make the body just over that.

  // large body must be > 64KB
  const std::string body_str((1 << 16) + 1, 'a');
  Buffer::InstancePtr large_body{new Buffer::OwnedImpl(body_str)};

  EXPECT_CALL(stream_encoder_, encodeData(BufferString(body_str), true));

  headers.setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, {});
  stream->sendHeaders(headers, false);
  stream->sendData(*large_body, true);

  // No retry timer create since body is too large to buffer and the retry will not be attempted.
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _)).Times(0);
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, _)).Times(0);

  // Expect failure response.
  expectResponseHeaders(stream_callbacks_, 503, true);
  EXPECT_CALL(stream_callbacks_, onComplete());

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder_->decodeHeaders(std::move(response_headers), true);

  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, DataBufferForRetryWithLargerBufferLimit) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));

  // Default buffer limit is 64KB, so make the body just over that.

  // large body must be > 64KB
  const std::string body_str((1 << 16) + 1, 'a');
  Buffer::InstancePtr large_body{new Buffer::OwnedImpl(body_str)};

  EXPECT_CALL(stream_encoder_, encodeData(BufferString(body_str), true));

  headers.setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);
  // Set buffer limit to larger than body size.
  AsyncClient::Stream* stream =
      client_.start(stream_callbacks_, AsyncClient::StreamOptions().setBufferLimit((1 << 16) + 2));
  stream->sendHeaders(headers, false);
  stream->sendData(*large_body, true);

  // Expect retry and retry timer create.
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder_->decodeHeaders(std::move(response_headers), true);

  // Retry request.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString(body_str), true));
  timer_->invokeCallback();

  // Normal response.
  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers2), true);
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, MultipleStreams) {
  // Start stream 1
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers(message_->headers());
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  // Start stream 2
  Buffer::InstancePtr body2{new Buffer::OwnedImpl("test body")};
  NiceMock<MockRequestEncoder> stream_encoder2;
  ResponseDecoder* response_decoder2{};
  MockAsyncClientStreamCallbacks stream_callbacks2;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder2 = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers2(message_->headers());
  EXPECT_CALL(stream_encoder2, encodeHeaders(HeaderMapEqualRef(&headers2), false));
  EXPECT_CALL(stream_encoder2, encodeData(BufferEqual(body2.get()), true));

  expectResponseHeaders(stream_callbacks2, 503, true);
  EXPECT_CALL(stream_callbacks2, onComplete());

  AsyncClient::Stream* stream2 = client_.start(stream_callbacks2, AsyncClient::StreamOptions());
  stream2->sendHeaders(headers2, false);
  stream2->sendData(*body2, true);

  // Finish stream 2.
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "503"}});
  ASSERT(response_decoder2);
  response_decoder2->decodeHeaders(std::move(response_headers2), true);

  // Finish stream 1.
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(*body, true);
}

TEST_F(AsyncClientImplTest, MultipleRequests) {
  // Send request 1
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  auto* request1 = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request1, nullptr);

  // Send request 2.
  RequestMessagePtr message2{new RequestMessageImpl()};
  HttpTestUtility::addDefaultHeaders(message2->headers());
  NiceMock<MockRequestEncoder> stream_encoder2;
  ResponseDecoder* response_decoder2{};
  MockAsyncClientCallbacks callbacks2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder2 = &decoder;
            return nullptr;
          });
  EXPECT_CALL(stream_encoder2, encodeHeaders(HeaderMapEqualRef(&message2->headers()), true));

  auto* request2 = client_.send(std::move(message2), callbacks2, AsyncClient::RequestOptions());
  EXPECT_NE(request2, nullptr);

  // Send request 3.
  RequestMessagePtr message3{new RequestMessageImpl()};
  HttpTestUtility::addDefaultHeaders(message3->headers());
  NiceMock<MockRequestEncoder> stream_encoder3;
  ResponseDecoder* response_decoder3{};
  MockAsyncClientCallbacks callbacks3;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder3, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder3 = &decoder;
            return nullptr;
          });
  EXPECT_CALL(stream_encoder3, encodeHeaders(HeaderMapEqualRef(&message3->headers()), true));

  auto* request3 = client_.send(std::move(message3), callbacks3, AsyncClient::RequestOptions());
  EXPECT_NE(request3, nullptr);

  // Finish request 2.
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(callbacks2, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks2, onSuccess_(_, _))
      .WillOnce([request2](const AsyncClient::Request& request, ResponseMessage* response) -> void {
        // Verify that callback is called with the same request handle as returned by
        // AsyncClient::send().
        EXPECT_EQ(request2, &request);
        EXPECT_EQ(503, Utility::getResponseStatus(response->headers()));
      });
  response_decoder2->decodeHeaders(std::move(response_headers2), true);

  // Finish request 1.
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  expectSuccess(request1, 200);
  response_decoder_->decodeData(data, true);

  // Finish request 3.
  ResponseHeaderMapPtr response_headers3(new TestResponseHeaderMapImpl{{":status", "500"}});
  EXPECT_CALL(callbacks3, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks3, onSuccess_(_, _))
      .WillOnce([request3](const AsyncClient::Request& request, ResponseMessage* response) -> void {
        // Verify that callback is called with the same request handle as returned by
        // AsyncClient::send().
        EXPECT_EQ(request3, &request);
        EXPECT_EQ(500, Utility::getResponseStatus(response->headers()));
      });
  response_decoder3->decodeHeaders(std::move(response_headers3), true);
}

TEST_F(AsyncClientImplTest, StreamAndRequest) {
  // Send request
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  // Start stream
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};
  NiceMock<MockRequestEncoder> stream_encoder2;
  ResponseDecoder* response_decoder2{};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder2 = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder2, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder2, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  // Finish stream.
  ResponseHeaderMapPtr response_headers2(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder2->decodeHeaders(std::move(response_headers2), false);
  response_decoder2->decodeData(*body, true);

  // Finish request.
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  expectSuccess(request, 200);
  response_decoder_->decodeData(data, true);
}

TEST_F(AsyncClientImplTest, StreamWithTrailers) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  TestRequestTrailerMapImpl trailers{{"some", "request_trailer"}};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), false));
  EXPECT_CALL(stream_encoder_, encodeTrailers(HeaderMapEqualRef(&trailers)));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), false));
  TestResponseTrailerMapImpl expected_trailers{{"some", "trailer"}};
  EXPECT_CALL(stream_callbacks_, onTrailers_(HeaderMapEqualRef(&expected_trailers)));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, false);
  stream->sendTrailers(trailers);

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(*body, false);
  response_decoder_->decodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});
}

TEST_F(AsyncClientImplTest, Trailers) {
  message_->body().add("test body");
  Buffer::Instance& data = message_->body();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(&data), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 200);
  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  response_decoder_->decodeData(data, false);
  response_decoder_->decodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});
}

TEST_F(AsyncClientImplTest, ImmediateReset) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 503);
  stream_encoder_.getStream().resetStream(StreamResetReason::RemoteReset);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());
}

TEST_F(AsyncClientImplTest, LocalResetAfterStreamStart) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), false));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), false));
  EXPECT_CALL(stream_callbacks_, onReset());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, false);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, false);

  stream->reset();
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, SendDataAfterRemoteClosure) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);

  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);
  stream->sendData(*body, true);
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, SendTrailersRemoteClosure) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  TestRequestTrailerMapImpl trailers;
  trailers.addCopy("x-test-trailer", "1");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);

  EXPECT_CALL(stream_encoder_, encodeTrailers(_)).Times(0);
  stream->sendTrailers(trailers);
  dispatcher_.clearDeferredDeleteList();
}

// Validate behavior when the stream's onHeaders() callback performs a stream
// reset.
TEST_F(AsyncClientImplTest, ResetInOnHeaders) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), false));

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false))
      .WillOnce([&stream](HeaderMap&, bool) { stream->reset(); });
  EXPECT_CALL(stream_callbacks_, onData(_, _)).Times(0);
  EXPECT_CALL(stream_callbacks_, onReset());

  stream->sendHeaders(headers, false);
  stream->sendData(*body, false);

  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);
  filter_callbacks->encodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false, "details");
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, RemoteResetAfterStreamStart) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), false));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), false));
  EXPECT_CALL(stream_callbacks_, onReset());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, false);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, false);

  stream_encoder_.getStream().resetStream(StreamResetReason::RemoteReset);
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, ResetAfterResponseStart) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onFailure(_, _))
      .WillOnce([sent_request = request](const AsyncClient::Request& request,
                                         AsyncClient::FailureReason reason) {
        // Verify that callback is called with the same request handle as returned by
        // AsyncClient::send().
        EXPECT_EQ(&request, sent_request);
        EXPECT_EQ(reason, AsyncClient::FailureReason::Reset);
      });

  ResponseHeaderMapPtr response_headers(new TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder_->decodeHeaders(std::move(response_headers), false);
  stream_encoder_.getStream().resetStream(StreamResetReason::RemoteReset);
}

TEST_F(AsyncClientImplTest, ResetStream) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  EXPECT_CALL(stream_callbacks_, onReset());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(message_->headers(), true);
  stream->reset();
}

TEST_F(AsyncClientImplTest, CancelRequest) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  AsyncClient::Request* request =
      client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_FALSE(request->context().has_value());
  request->cancel();
}

TEST_F(AsyncClientImplTracingTest, CancelRequest) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(parent_span_, spawnChild_(_, "async fake_cluster egress", _))
      .WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions().setParentSpan(parent_span_);
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _))
      .WillOnce([](Tracing::Span& span, const Http::ResponseHeaderMap* response_headers) {
        span.setTag("onBeforeFinalizeUpstreamSpan", "called");
        // Since this is  a failure, we expect no response headers.
        ASSERT_EQ(nullptr, response_headers);
      });
  AsyncClient::Request* request = client_.send(std::move(message_), callbacks_, options);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));

  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("0")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Canceled), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span, finishSpan());

  request->cancel();
}

TEST_F(AsyncClientImplTracingTest, CancelRequestAfterComplete) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(parent_span_, spawnChild_(_, "async fake_cluster egress", _))
      .WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions().setParentSpan(parent_span_);
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _))
      .WillOnce([](Tracing::Span& span, const Http::ResponseHeaderMap* response_headers) {
        span.setTag("onBeforeFinalizeUpstreamSpan", "called");
        // Since this is  a failure, we expect no response headers.
        ASSERT_EQ(nullptr, response_headers);
      });
  AsyncClient::Request* request = client_.send(std::move(message_), callbacks_, options);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));

  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("0")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Canceled), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span, finishSpan());
  request->cancel();
}

TEST_F(AsyncClientImplTest, DestroyWithActiveStream) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), false));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  EXPECT_CALL(stream_callbacks_, onReset());
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(message_->headers(), false);
}

TEST_F(AsyncClientImplTest, DestroyWithActiveRequest) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));

  auto* request = client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onFailure(_, _))
      .WillOnce([sent_request = request](const AsyncClient::Request& request,
                                         AsyncClient::FailureReason reason) {
        // Verify that callback is called with the same request handle as returned by
        // AsyncClient::send().
        EXPECT_EQ(&request, sent_request);
        EXPECT_EQ(reason, AsyncClient::FailureReason::Reset);
      });
}

TEST_F(AsyncClientImplTracingTest, DestroyWithActiveRequest) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(parent_span_, spawnChild_(_, "async fake_cluster egress", _))
      .WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions().setParentSpan(parent_span_);
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onFailure(_, _))
      .WillOnce([sent_request = request](const AsyncClient::Request& request,
                                         AsyncClient::FailureReason reason) {
        // Verify that callback is called with the same request handle as returned by
        // AsyncClient::send().
        EXPECT_EQ(&request, sent_request);
        EXPECT_EQ(reason, AsyncClient::FailureReason::Reset);
      });
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("0")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("-")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)))
      .Times(AnyNumber());
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ErrorReason), Eq("Reset")));
  EXPECT_CALL(*child_span, finishSpan());
}

TEST_F(AsyncClientImplTest, PoolFailure) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::Overflow,
                                    absl::string_view(), nullptr);
            return nullptr;
          });

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onSuccess_(_, _))
      .WillOnce([](const AsyncClient::Request& request, ResponseMessage* response) -> void {
        // The callback gets called before AsyncClient::send() completes, which means that we don't
        // have a request handle to compare to.
        EXPECT_NE(nullptr, &request);
        EXPECT_EQ(503, Utility::getResponseStatus(response->headers()));
      });

  EXPECT_EQ(nullptr, client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions()));

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());
}

TEST_F(AsyncClientImplTest, PoolFailureWithBody) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::Overflow,
                                    absl::string_view(), nullptr);
            return nullptr;
          });

  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks_, onSuccess_(_, _))
      .WillOnce([](const AsyncClient::Request& request, ResponseMessage* response) -> void {
        // The callback gets called before AsyncClient::send() completes, which means that we don't
        // have a request handle to compare to.
        EXPECT_NE(nullptr, &request);
        EXPECT_EQ(503, Utility::getResponseStatus(response->headers()));
      });
  message_->body().add("hello");
  EXPECT_EQ(nullptr, client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions()));

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());
}

class MockRequestContext : public AsyncClient::RequestContext {
public:
  ~MockRequestContext() override { onDestroy(); }
  MOCK_METHOD(void, onDestroy, ());
};

TEST_F(AsyncClientImplTest, ContextSuccess) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));

  StrictMock<MockAsyncClientCallbacks> callbacks;
  auto context = std::make_shared<StrictMock<MockRequestContext>>();
  MockRequestContext& context_ref = *context;
  AsyncClient::Request* request = client_.send(
      std::move(message_), callbacks, AsyncClient::RequestOptions().setContext(std::move(context)));
  ASSERT_NE(nullptr, request);
  EXPECT_EQ(&context_ref, request->context().ptr());

  EXPECT_CALL(callbacks, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks, onSuccess_(_, _))
      .WillOnce([&](const AsyncClient::Request& inner_request, ResponseMessage*) {
        EXPECT_EQ(&context_ref, inner_request.context().ptr());
      });
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);

  // The request is the last owner of the context and is deferred deleted.
  EXPECT_CALL(context_ref, onDestroy());
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, ContextCancel) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  StrictMock<MockAsyncClientCallbacks> callbacks;
  auto context = std::make_shared<StrictMock<MockRequestContext>>();
  MockRequestContext& context_ref = *context;
  AsyncClient::Request* request = client_.send(
      std::move(message_), callbacks, AsyncClient::RequestOptions().setContext(std::move(context)));
  ASSERT_NE(nullptr, request);

  EXPECT_CALL(callbacks, onBeforeFinalizeUpstreamSpan(_, _));
  request->cancel();

  EXPECT_CALL(context_ref, onDestroy());
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(AsyncClientImplTest, ContextOngoingRequestReset) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  auto headers = std::make_unique<TestRequestHeaderMapImpl>();
  HttpTestUtility::addDefaultHeaders(*headers);
  StrictMock<MockAsyncClientCallbacks> callbacks;
  auto context = std::make_shared<StrictMock<MockRequestContext>>();
  MockRequestContext& context_ref = *context;
  AsyncClient::OngoingRequest* request = client_.startRequest(
      std::move(headers), callbacks, AsyncClient::RequestOptions().setContext(std::move(context)));
  ASSERT_NE(nullptr, request);

  EXPECT_CALL(callbacks, onBeforeFinalizeUpstreamSpan(_, _));
  EXPECT_CALL(callbacks, onFailure(_, AsyncClient::FailureReason::Reset))
      .WillOnce([&](const AsyncClient::Request& inner_request, AsyncClient::FailureReason) {
        EXPECT_EQ(&context_ref, inner_request.context().ptr());
      });
  request->reset();

  EXPECT_CALL(context_ref, onDestroy());
  dispatcher_.clearDeferredDeleteList();
}

// The request fails while it is being started and is destroyed before send() returns.
TEST_F(AsyncClientImplTest, ContextImmediateFailure) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::Overflow,
                                    absl::string_view(), nullptr);
            return nullptr;
          });

  StrictMock<MockAsyncClientCallbacks> callbacks;
  auto context = std::make_shared<StrictMock<MockRequestContext>>();
  MockRequestContext& context_ref = *context;
  AsyncClient::RequestOptions options;
  options.setContext(std::move(context));
  {
    InSequence s;
    EXPECT_CALL(callbacks, onBeforeFinalizeUpstreamSpan(_, _));
    EXPECT_CALL(callbacks, onSuccess_(_, _))
        .WillOnce([&](const AsyncClient::Request& inner_request, ResponseMessage* response) {
          EXPECT_EQ(&context_ref, inner_request.context().ptr());
          EXPECT_EQ(503, Utility::getResponseStatus(response->headers()));
        });
  }
  EXPECT_EQ(nullptr, client_.send(std::move(message_), callbacks, options));

  // The options are now the last owner of the context.
  EXPECT_CALL(context_ref, onDestroy());
  options.setContext(nullptr);
}

// The request cannot be created: the callbacks are not called and the context is released.
TEST_F(AsyncClientImplTest, ContextCreationFailure) {
  envoy::config::route::v3::RetryPolicy retry_policy;
  TestUtility::loadFromYaml(R"EOF(
retry_back_off:
  base_interval: 10s
  max_interval: 3s
)EOF",
                            retry_policy);
  StrictMock<MockAsyncClientCallbacks> callbacks;
  auto context = std::make_shared<StrictMock<MockRequestContext>>();
  MockRequestContext& context_ref = *context;
  AsyncClient::RequestOptions options;
  options.setRetryPolicy(retry_policy).setContext(std::move(context));
  EXPECT_EQ(nullptr, client_.send(std::move(message_), callbacks, options));

  EXPECT_CALL(context_ref, onDestroy());
  options.setContext(nullptr);
}

TEST_F(AsyncClientImplTest, StreamTimeout) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(40), _));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  TestRequestHeaderMapImpl expected_timeout{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_timeout), false));
  EXPECT_CALL(stream_callbacks_, onData(_, true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(
      stream_callbacks_, AsyncClient::StreamOptions().setTimeout(std::chrono::milliseconds(40)));
  stream->sendHeaders(message_->headers(), true);
  timer_->invokeCallback();

  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_504").value());
}

TEST_F(AsyncClientImplTest, StreamTimeoutHeadReply) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  RequestMessagePtr message{new RequestMessageImpl()};
  message->headers().setMethod("HEAD");
  HttpTestUtility::addDefaultHeaders(message->headers(), false);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message->headers()), true));
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(40), _));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  TestRequestHeaderMapImpl expected_timeout{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_timeout), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(
      stream_callbacks_, AsyncClient::StreamOptions().setTimeout(std::chrono::milliseconds(40)));
  stream->sendHeaders(message->headers(), true);
  timer_->invokeCallback();
}

TEST_F(AsyncClientImplTest, RequestTimeout) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(40), _));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));

  auto* request =
      client_.send(std::move(message_), callbacks_,
                   AsyncClient::RequestOptions().setTimeout(std::chrono::milliseconds(40)));
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 504);
  timer_->invokeCallback();

  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_504").value());
}

TEST_F(AsyncClientImplTracingTest, RequestTimeout) {
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));

  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(40), _));
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  EXPECT_CALL(parent_span_, spawnChild_(_, "async fake_cluster egress", _))
      .WillOnce(Return(child_span));

  AsyncClient::RequestOptions options = AsyncClient::RequestOptions()
                                            .setParentSpan(parent_span_)
                                            .setTimeout(std::chrono::milliseconds(40));
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* request = client_.send(std::move(message_), callbacks_, options);
  EXPECT_NE(request, nullptr);

  expectSuccess(request, 504);

  EXPECT_CALL(*child_span, setTag(Eq("onBeforeFinalizeUpstreamSpan"), Eq("called")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpProtocol), Eq("HTTP/1.1")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().PeerAddress), Eq("10.0.0.1:443")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("fake_cluster")));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().UpstreamClusterName), Eq("observability_name")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().HttpStatusCode), Eq("504")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().ResponseFlags), Eq("UT")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)))
      .Times(AnyNumber());
  EXPECT_CALL(*child_span, finishSpan());
  timer_->invokeCallback();
}

TEST_F(AsyncClientImplTest, DisableTimer) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(200), _));
  EXPECT_CALL(*timer_, disableTimer());
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  AsyncClient::Request* request =
      client_.send(std::move(message_), callbacks_,
                   AsyncClient::RequestOptions().setTimeout(std::chrono::milliseconds(200)));
  EXPECT_CALL(callbacks_, onBeforeFinalizeUpstreamSpan(_, _));
  request->cancel();
}

TEST_F(AsyncClientImplTest, DisableTimerWithStream) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](StreamDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            return nullptr;
          });

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&message_->headers()), true));
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(std::chrono::milliseconds(40), _));
  EXPECT_CALL(*timer_, disableTimer());
  EXPECT_CALL(stream_encoder_.stream_, resetStream(_));
  EXPECT_CALL(stream_callbacks_, onReset());

  AsyncClient::Stream* stream = client_.start(
      stream_callbacks_, AsyncClient::StreamOptions().setTimeout(std::chrono::milliseconds(40)));
  stream->sendHeaders(message_->headers(), true);
  stream->reset();
}

TEST_F(AsyncClientImplTest, MultipleDataStream) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};
  Buffer::InstancePtr body2{new Buffer::OwnedImpl("test body2")};

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("x-envoy-internal", "true");
  headers.addCopy("x-forwarded-for", "127.0.0.1");
  headers.addCopy(":scheme", "http");

  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), false));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(stream_callbacks_, onHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), false));

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  stream->sendData(*body, false);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, false);

  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body2.get()), true));
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body2.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  stream->sendData(*body2, true);
  response_decoder_->decodeData(*body2, true);

  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                     .counter("internal.upstream_rq_200")
                     .value());
}

TEST_F(AsyncClientImplTest, WatermarkCallbacks) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  StrictMock<MockSidestreamWatermarkCallbacks> watermark_callbacks;
  stream->setWatermarkCallbacks(watermark_callbacks);
  stream->sendHeaders(headers_, false);
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark()).Times(2);
  filter_callbacks->onDecoderFilterAboveWriteBufferHighWatermark();
  EXPECT_TRUE(stream->isAboveWriteBufferHighWatermark());
  filter_callbacks->onDecoderFilterAboveWriteBufferHighWatermark();
  EXPECT_TRUE(stream->isAboveWriteBufferHighWatermark());
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark()).Times(2);
  filter_callbacks->onDecoderFilterBelowWriteBufferLowWatermark();
  EXPECT_TRUE(stream->isAboveWriteBufferHighWatermark());
  filter_callbacks->onDecoderFilterBelowWriteBufferLowWatermark();
  EXPECT_FALSE(stream->isAboveWriteBufferHighWatermark());
  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, DownstreamWatermarkCallbacks) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  StrictMock<MockSidestreamWatermarkCallbacks> sidestream_watermark_callbacks;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->setWatermarkCallbacks(sidestream_watermark_callbacks);
  stream->sendHeaders(headers_, false);
  StrictMock<MockDownstreamWatermarkCallbacks> downstream_watermark_callbacks;
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);
  EXPECT_CALL(sidestream_watermark_callbacks, addDownstreamWatermarkCallbacks);
  filter_callbacks->addDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(sidestream_watermark_callbacks, removeDownstreamWatermarkCallbacks);
  filter_callbacks->removeDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, RemoveWatermarkCallbacks) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  StrictMock<MockSidestreamWatermarkCallbacks> sidestream_watermark_callbacks;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->setWatermarkCallbacks(sidestream_watermark_callbacks);
  stream->sendHeaders(headers_, false);
  StrictMock<MockDownstreamWatermarkCallbacks> downstream_watermark_callbacks;
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);
  EXPECT_CALL(sidestream_watermark_callbacks, addDownstreamWatermarkCallbacks);
  filter_callbacks->addDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(sidestream_watermark_callbacks, removeDownstreamWatermarkCallbacks);
  stream->removeWatermarkCallbacks();
  EXPECT_CALL(stream_callbacks_, onReset());
}

// Verify that AsyncStreamImpl forwards downstream watermark registration and removal directly.
TEST_F(AsyncClientImplTest, DownstreamWatermarkCallbacksDirectForwarding) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  StrictMock<MockSidestreamWatermarkCallbacks> sidestream_watermark_callbacks;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->setWatermarkCallbacks(sidestream_watermark_callbacks);
  stream->sendHeaders(headers_, false);

  StrictMock<MockDownstreamWatermarkCallbacks> downstream_watermark_callbacks;
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);

  EXPECT_CALL(sidestream_watermark_callbacks,
              addDownstreamWatermarkCallbacks(testing::Ref(downstream_watermark_callbacks)));
  filter_callbacks->addDownstreamWatermarkCallbacks(downstream_watermark_callbacks);

  EXPECT_CALL(sidestream_watermark_callbacks,
              removeDownstreamWatermarkCallbacks(testing::Ref(downstream_watermark_callbacks)));
  stream->removeWatermarkCallbacks();

  // Subsequent teardown removal after removeWatermarkCallbacks() is a no-op.
  filter_callbacks->removeDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(stream_callbacks_, onReset());
}

// Verify flipping async_client_downstream_flow_control2 off mid-stream still unregisters cleanly.
TEST_F(AsyncClientImplTest, RemoveDownstreamWatermarkCallbacksAfterRuntimeFlagFlippedOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  StrictMock<MockSidestreamWatermarkCallbacks> sidestream_watermark_callbacks;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->setWatermarkCallbacks(sidestream_watermark_callbacks);
  stream->sendHeaders(headers_, false);

  StrictMock<MockDownstreamWatermarkCallbacks> downstream_watermark_callbacks;
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);

  EXPECT_CALL(sidestream_watermark_callbacks, addDownstreamWatermarkCallbacks(_));
  filter_callbacks->addDownstreamWatermarkCallbacks(downstream_watermark_callbacks);

  // Flip flag off mid-stream.
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "false"}});

  EXPECT_CALL(sidestream_watermark_callbacks, removeDownstreamWatermarkCallbacks(_));
  filter_callbacks->removeDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, RdsGettersTest) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers_, false);
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);
  auto route = filter_callbacks->route();
  ASSERT_TRUE(route.has_value());
  auto route_entry = route->routeEntry();
  ASSERT_NE(nullptr, route_entry);
  auto& path_match_criterion = route_entry->pathMatchCriterion();
  EXPECT_EQ("", path_match_criterion.matcher());
  EXPECT_EQ(Router::PathMatchType::None, path_match_criterion.matchType());
  const auto& route_config = route->virtualHost().routeConfig();
  EXPECT_EQ("", route_config.name());
  EXPECT_EQ(0, route_config.internalOnlyHeaders().size());
  auto cluster_info = filter_callbacks->clusterInfo();
  ASSERT_TRUE(cluster_info.has_value());
  EXPECT_EQ(cm_.thread_local_cluster_.cluster_.info_.get(), cluster_info.ptr());
  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, DumpState) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  Http::StreamDecoderFilterCallbacks* filter_callbacks =
      dynamic_cast<Http::AsyncStreamImpl*>(stream);

  std::stringstream out;
  filter_callbacks->scope().dumpState(out);
  std::string state = out.str();
  EXPECT_THAT(state, testing::HasSubstr("protocol_: 1"));

  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, ParentStreamInfo) {
  NiceMock<StreamInfo::MockStreamInfo> parent_stream_info;
  auto options = AsyncClient::StreamOptions();
  options.parent_context.stream_info = &parent_stream_info;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);
  EXPECT_TRUE(stream->streamInfo().parentStreamInfo().has_value());
  EXPECT_EQ(stream->streamInfo().parentStreamInfo().ptr(),
            dynamic_cast<const StreamInfo::StreamInfo*>(&parent_stream_info));
  stream->streamInfo().clearParentStreamInfo();
  EXPECT_FALSE(stream->streamInfo().parentStreamInfo().has_value());
}

TEST_F(AsyncClientImplTest, MetadataMatchCriteriaWithNullRoute) {
  NiceMock<StreamInfo::MockStreamInfo> parent_stream_info;

  auto options = AsyncClient::StreamOptions();
  options.parent_context.stream_info = &parent_stream_info;

  // Start the client - this should not crash
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  // Verify the parent stream info was set correctly
  EXPECT_TRUE(stream->streamInfo().parentStreamInfo().has_value());
  EXPECT_EQ(stream->streamInfo().parentStreamInfo().ptr(),
            dynamic_cast<const StreamInfo::StreamInfo*>(&parent_stream_info));
  EXPECT_NE(stream, nullptr);
  EXPECT_EQ(stream->streamInfo().route()->routeEntry()->metadataMatchCriteria(), nullptr);
}

TEST_F(AsyncClientImplTest, MetadataMatchCriteriaWithNullRouteEntry) {
  NiceMock<StreamInfo::MockStreamInfo> parent_stream_info;
  const auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  parent_stream_info.route_ = route;

  EXPECT_CALL(*route, routeEntry()).WillRepeatedly(Return(nullptr));

  auto options = AsyncClient::StreamOptions();
  options.parent_context.stream_info = &parent_stream_info;

  // Start the client - this should not crash
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  // Verify the parent stream info was set correctly
  EXPECT_TRUE(stream->streamInfo().parentStreamInfo().has_value());
  EXPECT_EQ(stream->streamInfo().parentStreamInfo().ptr(),
            dynamic_cast<const StreamInfo::StreamInfo*>(&parent_stream_info));
  EXPECT_EQ(stream->streamInfo().route()->routeEntry()->metadataMatchCriteria(), nullptr);
  EXPECT_NE(stream, nullptr);
}

TEST_F(AsyncClientImplTest, MetadataMatchCriteriaWithValidRouteEntry) {
  NiceMock<StreamInfo::MockStreamInfo> parent_stream_info;
  const auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  parent_stream_info.route_ = route;

  NiceMock<Router::MockRouteEntry> route_entry;
  const auto metadata_criteria =
      std::make_shared<Router::MetadataMatchCriteriaImpl>(Protobuf::Struct());
  EXPECT_CALL(*route, routeEntry()).WillRepeatedly(Return(&route_entry));

  EXPECT_CALL(route_entry, metadataMatchCriteria()).WillRepeatedly(Return(metadata_criteria.get()));

  auto options = AsyncClient::StreamOptions();
  options.parent_context.stream_info = &parent_stream_info;

  // Start the client - this should set metadata_matching_criteria
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  EXPECT_NE(stream, nullptr);

  // Verify the parent stream info was set correctly
  EXPECT_TRUE(stream->streamInfo().parentStreamInfo().has_value());
  EXPECT_EQ(stream->streamInfo().parentStreamInfo().ptr(),
            dynamic_cast<const StreamInfo::StreamInfo*>(&parent_stream_info));
  EXPECT_EQ(stream->streamInfo().route()->routeEntry()->metadataMatchCriteria(),
            metadata_criteria.get());
}

TEST_F(AsyncClientImplTest, StreamOptionsProtocol) {
  AsyncClient::Stream* stream = client_.start(
      stream_callbacks_, AsyncClient::StreamOptions().setProtocol(Http::Protocol::Http2));
  EXPECT_EQ(stream->streamInfo().protocol(), Http::Protocol::Http2);

  EXPECT_CALL(stream_callbacks_, onReset());
}

TEST_F(AsyncClientImplTest, StreamOptionsEquality) {
  AsyncClient::StreamOptions opts1;
  AsyncClient::StreamOptions opts2;
  EXPECT_EQ(opts1, opts2);

  opts1.setProtocol(Http::Protocol::Http2);
  EXPECT_NE(opts1, opts2);

  opts2.setProtocol(Http::Protocol::Http2);
  EXPECT_EQ(opts1, opts2);
}

TEST_F(AsyncClientImplTest, GrpcStreamSetsHttp2Protocol) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_,
              httpConnPool(_, _, Eq(std::make_optional(Http::Protocol::Http2)), _));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setContentType("application/grpc");

  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  EXPECT_EQ(stream->streamInfo().protocol(), Http::Protocol::Http11);

  stream->sendHeaders(headers, false);
  EXPECT_EQ(stream->streamInfo().protocol(), Http::Protocol::Http2);
  stream->sendData(*body, true);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);
}

TEST_F(AsyncClientImplTest, NonGrpcStreamRetainsHttp11Protocol) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_,
              httpConnPool(_, _, Eq(std::make_optional(Http::Protocol::Http11)), _));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(
          [&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                  stream_info_, {});
            response_decoder_ = &decoder;
            return nullptr;
          });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);

  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  EXPECT_EQ(stream->streamInfo().protocol(), Http::Protocol::Http11);

  stream->sendHeaders(headers, false);
  EXPECT_EQ(stream->streamInfo().protocol(), Http::Protocol::Http11);
  stream->sendData(*body, true);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);
}

class CancelTrackingHostSelectionHandle : public Upstream::AsyncHostSelectionHandle {
public:
  explicit CancelTrackingHostSelectionHandle(bool& cancelled) : cancelled_(cancelled) {}
  void cancel() override { cancelled_ = true; }

private:
  bool& cancelled_;
};

// The cluster's load balancer selects the host asynchronously, so the router stops on the request
// headers until the test completes the selection.
class AsyncClientImplAsyncHostTest : public AsyncClientImplTest {
public:
  AsyncClientImplAsyncHostTest() {
    ON_CALL(cm_.thread_local_cluster_, chooseHost(_))
        .WillByDefault([this](Upstream::LoadBalancerContext* context) {
          lb_context_ = context;
          return Upstream::HostSelectionResponse{
              nullptr, std::make_unique<CancelTrackingHostSelectionHandle>(cancelled_)};
        });
    // No upstream stream starts before the host is selected.
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _)).Times(0);
  }

  void expectPoolReady() {
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
        .WillOnce([this](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
                         const ConnectionPool::Instance::StreamOptions&) {
          callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                stream_info_, {});
          response_decoder_ = &decoder;
          return nullptr;
        });
  }

  void completeHostSelection(Upstream::HostConstSharedPtr host) {
    ASSERT_NE(nullptr, lb_context_);
    lb_context_->onAsyncHostSelection(std::move(host), "");
  }

  Upstream::LoadBalancerContext* lb_context_{};
  bool cancelled_{};
};

TEST_F(AsyncClientImplAsyncHostTest, RequestBodyWaitsForHost) {
  message_->body().add("test body");
  AsyncClient::Request* request =
      client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  ASSERT_NE(request, nullptr);
  EXPECT_FALSE(cancelled_);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  expectSuccess(request, 200);
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, StreamDataAndTrailersWaitForHost) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl first("first ");
  stream->sendData(first, false);
  Buffer::OwnedImpl second("second");
  stream->sendData(second, false);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  stream->sendTrailers(trailers);
  EXPECT_FALSE(cancelled_);

  expectPoolReady();
  {
    InSequence s;
    EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
    EXPECT_CALL(stream_encoder_, encodeData(BufferString("first second"), false));
    EXPECT_CALL(stream_encoder_, encodeTrailers(HeaderMapEqualRef(&trailers)));
  }
  // ResponseToReplayedDataStopsTrailerReplay relies on this log line.
  EXPECT_LOG_CONTAINS("debug", "router decoding trailers",
                      completeHostSelection(cm_.thread_local_cluster_.lb_.host_));

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, StreamTrailersWithoutDataWaitForHost) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  stream->sendTrailers(trailers);

  expectPoolReady();
  {
    InSequence s;
    EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
    EXPECT_CALL(stream_encoder_, encodeTrailers(HeaderMapEqualRef(&trailers)));
  }
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, ResponseToReplayedDataStopsTrailerReplay) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl data("test body");
  stream->sendData(data, false);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  stream->sendTrailers(trailers);

  // The upstream answers the replayed data with a complete response, which completes the stream
  // and destroys the router before the trailers replay, so the trailers never reach the router.
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), false))
      .WillOnce([this](Buffer::Instance&, bool) {
        response_decoder_->decodeHeaders(
            ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
      });
  EXPECT_CALL(stream_encoder_, encodeTrailers(_)).Times(0);
  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  EXPECT_CALL(stream_callbacks_, onReset()).Times(0);
  EXPECT_LOG_NOT_CONTAINS("debug", "router decoding trailers",
                          completeHostSelection(cm_.thread_local_cluster_.lb_.host_));
}

TEST_F(AsyncClientImplAsyncHostTest, DataAfterHostSelectionGoesStraightToTheRouter) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl first("first ");
  stream->sendData(first, false);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("first "), false));
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  EXPECT_CALL(stream_encoder_, encodeData(BufferString("second"), false));
  Buffer::OwnedImpl second("second");
  stream->sendData(second, false);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  EXPECT_CALL(stream_encoder_, encodeTrailers(HeaderMapEqualRef(&trailers)));
  stream->sendTrailers(trailers);

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, SendAfterHeldEndOfStreamIsIgnored) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl data("test body");
  stream->sendData(data, true);
  Buffer::OwnedImpl extra("extra");
  stream->sendData(extra, true);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  stream->sendTrailers(trailers);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));
  EXPECT_CALL(stream_encoder_, encodeTrailers(_)).Times(0);
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, DataOverBufferLimitResetsWhileWaitingForHost) {
  AsyncClient::Stream* stream =
      client_.start(stream_callbacks_, AsyncClient::StreamOptions().setBufferLimit(8));
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl first("1234");
  stream->sendData(first, false);
  // The held body may reach the limit exactly.
  Buffer::OwnedImpl second("5678");
  stream->sendData(second, false);
  EXPECT_FALSE(cancelled_);

  EXPECT_CALL(stream_callbacks_, onReset());
  Buffer::OwnedImpl third("9");
  stream->sendData(third, false);
  EXPECT_TRUE(cancelled_);
}

TEST_F(AsyncClientImplAsyncHostTest, ZeroBufferLimitHoldsAnyBodyWhileWaitingForHost) {
  AsyncClient::Stream* stream =
      client_.start(stream_callbacks_, AsyncClient::StreamOptions().setBufferLimit(0));
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  const std::string body(2 * kDefaultDecoderBufferLimit, 'a');
  Buffer::OwnedImpl data(body);
  stream->sendData(data, true);
  EXPECT_FALSE(cancelled_);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString(body), true));
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, ResetWhileBodyWaitsForHost) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl data("test body");
  stream->sendData(data, true);

  EXPECT_CALL(stream_callbacks_, onReset());
  stream->reset();
  EXPECT_TRUE(cancelled_);
}

TEST_F(AsyncClientImplAsyncHostTest, ResponseBeforeBodyReplaysCompletesStream) {
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl data("test body");
  stream->sendData(data, true);
  TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  stream->sendTrailers(trailers);

  // The upstream answers with a complete response as soon as it gets the request headers, which
  // completes the stream before the router continues, so nothing pending is replayed.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([this](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
                       const ConnectionPool::Instance::StreamOptions&) {
        response_decoder_ = &decoder;
        callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                              stream_info_, {});
        return nullptr;
      });
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false))
      .WillOnce([this](const RequestHeaderMap&, bool) {
        response_decoder_->decodeHeaders(
            ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
        return Http::okStatus();
      });
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);
  EXPECT_CALL(stream_encoder_, encodeTrailers(_)).Times(0);
  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  EXPECT_CALL(stream_callbacks_, onReset()).Times(0);
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);
}

// A buffered request's body is also the router's retry buffer, so holding it until the host is
// selected must leave it in place for a retry.
TEST_F(AsyncClientImplAsyncHostTest, HeldRequestBodyIsSentAgainOnRetry) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));
  message_->headers().setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);
  message_->body().add("test body");
  AsyncClient::Request* request =
      client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  ASSERT_NE(request, nullptr);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  // The retry selects its host synchronously.
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillOnce([this] {
    return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
  });
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "503"}}), true);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("test body"), true));
  timer_->invokeCallback();

  expectSuccess(request, 200);
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

// Data sent while a retry awaits its host goes to the router, which buffers it for the retry, as
// it does under the connection manager.
TEST_F(AsyncClientImplAsyncHostTest, DataDuringRetryHostSelectionReachesRetry) {
  ON_CALL(factory_context_.runtime_loader_.snapshot_, featureEnabled("upstream.use_retry", 100))
      .WillByDefault(Return(true));
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillOnce([this] {
    return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
  });
  expectPoolReady();
  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setReferenceEnvoyRetryOn(Headers::get().EnvoyRetryOnValues._5xx);
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("first "), false));
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, AsyncClient::StreamOptions());
  stream->sendHeaders(headers, false);
  Buffer::OwnedImpl first("first ");
  stream->sendData(first, false);

  // The upstream fails the first attempt, and the retry selects its host asynchronously.
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([this](Upstream::LoadBalancerContext* context) {
        lb_context_ = context;
        return Upstream::HostSelectionResponse{
            nullptr, std::make_unique<CancelTrackingHostSelectionHandle>(cancelled_)};
      });
  timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "503"}}), true);
  timer_->invokeCallback();

  Buffer::OwnedImpl second("second");
  stream->sendData(second, true);
  EXPECT_FALSE(cancelled_);

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferString("first second"), true));
  completeHostSelection(cm_.thread_local_cluster_.lb_.host_);

  expectResponseHeaders(stream_callbacks_, 200, true);
  EXPECT_CALL(stream_callbacks_, onComplete());
  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(AsyncClientImplAsyncHostTest, FailedHostSelectionSendsLocalReplyWithoutBody) {
  message_->body().add("test body");
  AsyncClient::Request* request =
      client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions());
  ASSERT_NE(request, nullptr);

  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);
  expectSuccess(request, 503);
  completeHostSelection(nullptr);
}

TEST_F(AsyncClientImplAsyncHostTest, RequestBodyResetsWhileWaitingForHostWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_buffer_until_host_selected", "false"}});

  message_->body().add("test body");
  EXPECT_CALL(callbacks_, onFailure(_, AsyncClient::FailureReason::Reset));
  EXPECT_EQ(nullptr, client_.send(std::move(message_), callbacks_, AsyncClient::RequestOptions()));
  EXPECT_TRUE(cancelled_);
}

} // namespace

// Must not be in anonymous namespace for friend to work.
class AsyncClientImplUnitTest : public AsyncClientImplTest {
public:
  AsyncClientImplUnitTest() {
    envoy::config::route::v3::RetryPolicy proto_policy;
    auto policy_or_error = Router::RetryPolicyImpl::create(
        proto_policy, ProtobufMessage::getNullValidationVisitor(), client_.factory_context_);
    THROW_IF_NOT_OK_REF(policy_or_error.status());
    retry_policy_ = std::move(policy_or_error.value());
    EXPECT_TRUE(retry_policy_.get());

    route_impl_ = *NullRouteImpl::create(
        client_.cluster_->name(), retry_policy_, regex_engine_, std::nullopt,
        Protobuf::RepeatedPtrField<envoy::config::route::v3::RouteAction::HashPolicy>());
  }

  std::shared_ptr<Router::RetryPolicyImpl> retry_policy_;
  Regex::GoogleReEngine regex_engine_;
  std::unique_ptr<NullRouteImpl> route_impl_;
  std::unique_ptr<Http::AsyncStreamImpl> stream_ = std::move(
      Http::AsyncStreamImpl::create(client_, stream_callbacks_, AsyncClient::StreamOptions())
          .value());
  NullVirtualHost vhost_;
  NullCommonConfig config_;

  void setProtoRetryPolicy(const std::string& yaml_config) {
    envoy::config::route::v3::RetryPolicy retry_policy;

    TestUtility::loadFromYaml(yaml_config, retry_policy);

    stream_ = std::move(
        Http::AsyncStreamImpl::create(client_, stream_callbacks_,
                                      AsyncClient::StreamOptions().setRetryPolicy(retry_policy))
            .value());
  }

  void setRetryPolicy(const std::string& yaml_config) {
    envoy::config::route::v3::RetryPolicy proto_policy;

    TestUtility::loadFromYaml(yaml_config, proto_policy);
    auto policy_or_error = Router::RetryPolicyImpl::create(
        proto_policy, ProtobufMessage::getNullValidationVisitor(), client_.factory_context_);
    THROW_IF_NOT_OK_REF(policy_or_error.status());
    retry_policy_ = std::move(policy_or_error.value());
    EXPECT_TRUE(retry_policy_.get());

    stream_ = std::move(
        Http::AsyncStreamImpl::create(client_, stream_callbacks_,
                                      AsyncClient::StreamOptions().setRetryPolicy(retry_policy_))
            .value());
  }

  const Router::RouteEntry& getRouteFromStream() { return *(stream_->route_->routeEntry()); }
};

// Test the extended fake route that AsyncClient uses.
TEST_F(AsyncClientImplUnitTest, NullRouteImplInitTest) {
  auto& route_entry = *(route_impl_->routeEntry());

  EXPECT_EQ(nullptr, route_impl_->decorator());
  EXPECT_EQ(nullptr, route_impl_->tracingConfig());
  EXPECT_EQ(Code::InternalServerError, route_entry.clusterNotFoundResponseCode());
  EXPECT_EQ(nullptr, route_entry.corsPolicy());
  EXPECT_EQ(nullptr, route_entry.hashPolicy());
  EXPECT_EQ(1, route_entry.hedgePolicy().initialRequests());
  EXPECT_EQ(0, route_entry.hedgePolicy().additionalRequestChance().numerator());
  EXPECT_FALSE(route_entry.hedgePolicy().hedgeOnPerTryTimeout());
  EXPECT_EQ(nullptr, route_entry.metadataMatchCriteria());
  EXPECT_TRUE(route_entry.rateLimitPolicy().empty());
  EXPECT_TRUE(route_entry.rateLimitPolicy().getApplicableRateLimit(0).empty());
  EXPECT_EQ(std::nullopt, route_entry.idleTimeout());
  EXPECT_EQ(std::nullopt, route_entry.grpcTimeoutOffset());
  EXPECT_TRUE(route_entry.opaqueConfig().empty());
  EXPECT_TRUE(route_entry.includeVirtualHostRateLimits());
  EXPECT_EQ(nullptr, route_impl_->typedMetadata().get<Config::TypedMetadata::Object>("bar"));
  EXPECT_TRUE(route_entry.upgradeMap().empty());
  EXPECT_EQ(false, route_entry.internalRedirectPolicy().enabled());
  EXPECT_TRUE(route_entry.shadowPolicies().empty());
  EXPECT_TRUE(route_impl_->virtualHost().rateLimitPolicy().empty());
  EXPECT_EQ(nullptr, route_impl_->virtualHost().corsPolicy());
  EXPECT_FALSE(route_impl_->virtualHost().includeAttemptCountInRequest());
  EXPECT_FALSE(route_impl_->virtualHost().includeAttemptCountInResponse());
  EXPECT_FALSE(route_impl_->virtualHost().routeConfig().usesVhds());
  EXPECT_EQ(nullptr, route_entry.tlsContextMatchCriteria());
}

TEST_F(AsyncClientImplUnitTest, AsyncStreamImplInitTestWithProtoRetryPolicy) {
  const std::string yaml = R"EOF(
per_try_timeout: 30s
num_retries: 10
retry_on: 5xx,gateway-error,connect-failure,reset
retry_back_off:
  base_interval: 0.01s
  max_interval: 30s
)EOF";

  setProtoRetryPolicy(yaml);

  auto& route_entry = getRouteFromStream();

  EXPECT_EQ(route_entry.retryPolicy()->numRetries(), 10);
  EXPECT_EQ(route_entry.retryPolicy()->perTryTimeout(), std::chrono::seconds(30));
  EXPECT_EQ(Router::RetryPolicy::RETRY_ON_CONNECT_FAILURE | Router::RetryPolicy::RETRY_ON_5XX |
                Router::RetryPolicy::RETRY_ON_GATEWAY_ERROR | Router::RetryPolicy::RETRY_ON_RESET,
            route_entry.retryPolicy()->retryOn());

  EXPECT_EQ(route_entry.retryPolicy()->baseInterval(), std::chrono::milliseconds(10));
  EXPECT_EQ(route_entry.retryPolicy()->maxInterval(), std::chrono::seconds(30));
}

TEST_F(AsyncClientImplUnitTest, AsyncStreamImplInitTestWithInvalidRetryPolicy) {
  // Set an invalid retry back off.
  const std::string yaml = R"EOF(
per_try_timeout: 30s
num_retries: 10
retry_on: 5xx,gateway-error,connect-failure,reset
retry_back_off:
  base_interval: 10s
  max_interval: 3s
)EOF";
  envoy::config::route::v3::RetryPolicy retry_policy;
  TestUtility::loadFromYaml(yaml, retry_policy);

  absl::StatusOr<std::unique_ptr<AsyncStreamImpl>> stream_or_error = Http::AsyncStreamImpl::create(
      client_, stream_callbacks_, AsyncClient::StreamOptions().setRetryPolicy(retry_policy));
  EXPECT_THAT(stream_or_error, Not(IsOk()));
}

TEST_F(AsyncClientImplUnitTest, AsyncStreamImplInitTestWithRetryPolicy) {
  const std::string yaml = R"EOF(
per_try_timeout: 30s
num_retries: 10
retry_on: 5xx,gateway-error,connect-failure,reset,reset-before-request
retry_back_off:
  base_interval: 0.01s
  max_interval: 30s
)EOF";

  setRetryPolicy(yaml);
  auto& route_entry = getRouteFromStream();

  EXPECT_EQ(route_entry.retryPolicy()->numRetries(), 10);
  EXPECT_EQ(route_entry.retryPolicy()->perTryTimeout(), std::chrono::seconds(30));
  EXPECT_EQ(Router::RetryPolicy::RETRY_ON_CONNECT_FAILURE | Router::RetryPolicy::RETRY_ON_5XX |
                Router::RetryPolicy::RETRY_ON_GATEWAY_ERROR | Router::RetryPolicy::RETRY_ON_RESET |
                Router::RetryPolicy::RETRY_ON_RESET_BEFORE_REQUEST,
            route_entry.retryPolicy()->retryOn());

  EXPECT_EQ(route_entry.retryPolicy()->baseInterval(), std::chrono::milliseconds(10));
  EXPECT_EQ(route_entry.retryPolicy()->maxInterval(), std::chrono::seconds(30));
}

TEST_F(AsyncClientImplUnitTest, NullConfig) {
  EXPECT_FALSE(config_.mostSpecificHeaderMutationsWins());
}

TEST_F(AsyncClientImplTest, UpstreamOverrideHost) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};
  Upstream::LoadBalancerContext::OverrideHost override_host{"192.168.1.100:8080", true};

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        // Verify that the upstream override host is passed through the load balancer context
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_TRUE(retrieved_override.has_value());
        EXPECT_EQ(retrieved_override->host, "192.168.1.100:8080");
        EXPECT_EQ(retrieved_override->strict, true);
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  // Verify that the load balancer queries for the upstream override host
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) {
        // The load balancer should call overrideHostToSelect() to get the override
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_TRUE(retrieved_override.has_value());
        EXPECT_EQ(retrieved_override->host, "192.168.1.100:8080");
        EXPECT_EQ(retrieved_override->strict, true);
        return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
      });

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
                    const ConnectionPool::Instance::StreamOptions&) {
        callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                              stream_info_, {});
        response_decoder_ = &decoder;
        return nullptr;
      });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::StreamOptions options;
  options.setUpstreamOverrideHost(override_host);
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);
}

TEST_F(AsyncClientImplTest, UpstreamOverrideHostNotStrict) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};
  Upstream::LoadBalancerContext::OverrideHost override_host{"example.com:8080", false};

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        // Verify that the non-strict upstream override host is passed correctly
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_TRUE(retrieved_override.has_value());
        EXPECT_EQ(retrieved_override->host, "example.com:8080");
        EXPECT_EQ(retrieved_override->strict, false);
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  // Verify that the load balancer queries for the non-strict upstream override host
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) {
        // The load balancer should call overrideHostToSelect() to get the override
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_TRUE(retrieved_override.has_value());
        EXPECT_EQ(retrieved_override->host, "example.com:8080");
        EXPECT_EQ(retrieved_override->strict, false);
        return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
      });

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
                    const ConnectionPool::Instance::StreamOptions&) {
        callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                              stream_info_, {});
        response_decoder_ = &decoder;
        return nullptr;
      });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::StreamOptions options;
  options.setUpstreamOverrideHost(override_host);
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);
}

TEST_F(AsyncClientImplTest, NoUpstreamOverrideHost) {
  Buffer::InstancePtr body{new Buffer::OwnedImpl("test body")};

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        // Verify that no upstream override host is set when not specified
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_FALSE(retrieved_override.has_value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  // Verify that the load balancer queries for override host and gets nullopt
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) {
        // The load balancer should call overrideHostToSelect() but get nullopt
        auto retrieved_override = context->overrideHostToSelect();
        EXPECT_FALSE(retrieved_override.has_value());
        return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
      });

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](ResponseDecoder& decoder, ConnectionPool::Callbacks& callbacks,
                    const ConnectionPool::Instance::StreamOptions&) {
        callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                              stream_info_, {});
        response_decoder_ = &decoder;
        return nullptr;
      });

  TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(stream_encoder_, encodeHeaders(HeaderMapEqualRef(&headers), false));
  EXPECT_CALL(stream_encoder_, encodeData(BufferEqual(body.get()), true));

  expectResponseHeaders(stream_callbacks_, 200, false);
  EXPECT_CALL(stream_callbacks_, onData(BufferEqual(body.get()), true));
  EXPECT_CALL(stream_callbacks_, onComplete());

  AsyncClient::StreamOptions options;
  AsyncClient::Stream* stream = client_.start(stream_callbacks_, options);

  stream->sendHeaders(headers, false);
  stream->sendData(*body, true);

  response_decoder_->decodeHeaders(
      ResponseHeaderMapPtr(new TestResponseHeaderMapImpl{{":status", "200"}}), false);
  response_decoder_->decodeData(*body, true);
}

} // namespace Http
} // namespace Envoy
