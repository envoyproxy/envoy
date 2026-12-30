#ifdef ENVOY_GOOGLE_GRPC
#include "envoy/config/core/v3/grpc_service.pb.h"

#include "source/common/grpc/google_async_client_impl.h"

#endif

#include "envoy/http/header_map.h"
#include "envoy/tracing/trace_context.h"
#include "envoy/tracing/trace_driver.h"

#include "test/common/grpc/grpc_client_integration_test_harness.h"
#include "test/test_common/test_runtime.h"

#include "absl/strings/string_view.h"
#include "gtest/gtest.h"

using testing::Eq;

namespace Envoy {
namespace Grpc {
namespace {

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, EnvoyGrpcFlowControlTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         EnvoyGrpcClientIntegrationParamTest::protocolTestParamsToString);

TEST_P(EnvoyGrpcFlowControlTest, BasicStreamWithFlowControl) {
  // Configure the connection buffer limit to 1KB
  connection_buffer_limits_ = 1024;
  // Create large request string that will trigger watermark given buffer limit above.
  std::string large_request = std::string(64 * 1024, 'a');

  initialize();
  auto stream = createStream(empty_metadata_);

  testing::NiceMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;

  // Registering the new watermark callback.
  stream->grpc_stream_->setWatermarkCallbacks(watermark_callbacks);
  // Expect that flow control kicks in and watermark calls are triggered.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());

  // Create send request with large request string.
  helloworld::HelloRequest request_msg;
  request_msg.set_name(large_request);

  RequestArgs request_args;
  request_args.request = &request_msg;
  stream->sendRequest(request_args);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

TEST_P(EnvoyGrpcFlowControlTest, BasicStreamFlowControlWithStreamOption) {
  // Configure the connection buffer limit to 1KB
  connection_buffer_limits_ = 1024;
  // Create large request string that will trigger watermark given buffer limit above.
  std::string large_request = std::string(64 * 1024, 'a');

  // Set watermark_callbacks_ so that sidestream watermark callback will be registered with stream
  // options.
  testing::NiceMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;
  watermark_callbacks_ = &watermark_callbacks;

  initialize();
  auto stream = createStream(empty_metadata_);

  // Expect that flow control kicks in and watermark calls are triggered.
  EXPECT_CALL(watermark_callbacks, onSidestreamAboveHighWatermark());
  EXPECT_CALL(watermark_callbacks, onSidestreamBelowLowWatermark());

  // Create send request with large request string.
  helloworld::HelloRequest request_msg;
  request_msg.set_name(large_request);

  RequestArgs request_args;
  request_args.request = &request_msg;
  stream->sendRequest(request_args);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Verify that when a stream error occurs while end_stream is false (e.g., non-200 HTTP response
// headers with a body), watermark callbacks registered via setWatermarkCallbacks() are
// unregistered before onRemoteClose() is invoked. Otherwise, an owner that destroys its watermark
// callbacks inside onRemoteClose() would hit a use-after-free when cleanup() subsequently calls
// removeWatermarkCallbacks() with async_client_downstream_flow_control2 enabled.
TEST_P(EnvoyGrpcFlowControlTest, WatermarkCallbacksDestroyedInOnRemoteCloseOnStreamError) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  initialize();

  auto stream = std::make_unique<HelloworldStream>(dispatcher_helper_);
  EXPECT_CALL(*stream, onCreateInitialMetadata(_));

  auto watermark_callbacks =
      std::make_unique<testing::StrictMock<Http::MockSidestreamWatermarkCallbacks>>();
  EXPECT_CALL(*watermark_callbacks, addDownstreamWatermarkCallbacks(_));

  stream->grpc_stream_ =
      grpc_client_->start(*method_descriptor_, *stream, Http::AsyncClient::StreamOptions());
  ASSERT_NE(stream->grpc_stream_, nullptr);
  stream->grpc_stream_->setWatermarkCallbacks(*watermark_callbacks);

  AssertionResult result = fake_upstream_->waitForHttpConnection(*dispatcher_, fake_connection_);
  RELEASE_ASSERT(result, result.message());
  fake_streams_.emplace_back();
  result = fake_connection_->waitForNewStream(*dispatcher_, fake_streams_.back());
  RELEASE_ASSERT(result, result.message());
  stream->fake_stream_ = fake_streams_.back().get();
  expectInitialHeaders(*stream->fake_stream_, empty_metadata_);

  bool removed_before_remote_close = false;
  EXPECT_CALL(*stream, onReceiveInitialMetadata_(_));
  EXPECT_CALL(*stream, onReceiveTrailingMetadata_(_));
  EXPECT_CALL(*watermark_callbacks, removeDownstreamWatermarkCallbacks(_))
      .WillOnce([&removed_before_remote_close] { removed_before_remote_close = true; });
  EXPECT_CALL(*stream, onRemoteClose(Status::WellKnownGrpcStatus::Unavailable, _))
      .WillOnce([this, &watermark_callbacks, &removed_before_remote_close] {
        EXPECT_TRUE(removed_before_remote_close);
        watermark_callbacks.reset();
        dispatcher_helper_.exitDispatcherIfNeeded();
      });
  dispatcher_helper_.setStreamEventPending();

  // Send a non-200 HTTP response with end_stream=false so the router has not yet completed the
  // upstream request when Grpc::AsyncStreamImpl::onHeaders() triggers streamError().
  stream->fake_stream_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}},
                                      /*end_stream=*/false);
  dispatcher_helper_.runDispatcher();
  stream->waitForReset();
}

// Parameterize the loopback test server socket address and gRPC client type.
INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, GrpcClientIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         GrpcClientIntegrationParamTest::protocolTestParamsToString);

// Validate that a simple request-reply stream works.
TEST_P(GrpcClientIntegrationTest, BasicStream) {
  initialize();
  auto stream = createStream(empty_metadata_);
  // Send request without END_STREAM set to true.
  // gRPC protocol allows server to send trailers before the client half-closed, however
  // it indicates that the server is no longer interested in the client data (this is relevant when
  // the client is streaming). gRPC server sends RST_STREAM after trailers if client had not yet
  // half-closed. It is ok for the client to reset the stream in this case as well.
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  // Skip encoding RST_STREAM to document the behavior of the Envoy and gRPC clients
  dispatcher_helper_.runDispatcher();

  // The client resets the stream in this case.
  if (clientType() == ClientType::EnvoyGrpc) {
    // Envoy gRPC based AsyncGrpcClient also increments a counter.
    EXPECT_EQ(
        cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(), 1);
  }
  stream->waitForReset();
}

TEST_P(GrpcClientIntegrationTest, BasicStreamWithGracefulClose) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->closeStream();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
  EXPECT_EQ(cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(),
            0);
}

TEST_P(GrpcClientIntegrationTest, BasicStreamDeleteOnRemoteClose) {
  setOnDeleteCallback();
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->runDispatcherUntilResponseReceived();

  stream->closeStream();
  stream->waitForRemoteCloseAndDelete();
  stream->encodeServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  runDispatcherUntilStreamDeletion();
  EXPECT_EQ(cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(),
            0);
}

TEST_P(GrpcClientIntegrationTest, BasicStreamDeleteOnTimeout) {
  // Make remote close timeout small, so that the test does not timeout.
  remote_close_timeout_ = std::chrono::milliseconds(100);
  setOnDeleteCallback();
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->runDispatcherUntilResponseReceived();

  stream->closeStream();
  stream->waitForRemoteCloseAndDelete();
  runDispatcherUntilStreamDeletion();
  // Stream is reset if remote close timer expires.
  if (clientType() == ClientType::EnvoyGrpc) {
    // Envoy gRPC based AsyncGrpcClient also increments a counter.
    EXPECT_EQ(
        cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(), 1);
  }
}

// Validate that a simple request-reply stream works.
TEST_P(GrpcClientIntegrationTest, BasicStreamGracefulClose) {
  initialize();
  auto stream = createStream(empty_metadata_);
  // Send request with end_stream set to true, causing gRPC client to half close
  // the stream.
  RequestArgs request_args{nullptr, true};
  stream->sendRequest(request_args);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();

  // AsyncGrpcClient should not cause local reset, completing the stream gracefully.
  EXPECT_EQ(cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(),
            0);
  stream->waitForEndStream();
}

TEST_P(GrpcClientIntegrationTest, BasicStreamWithServerReset) {
  initialize();
  auto stream = createStream(empty_metadata_);
  // Send request without END_STREAM set to true.
  // gRPC protocol allows server to send trailers before the client half-closed, however
  // it indicates that the server is no longer interested in the client data (this is relevant when
  // the client is streaming). gRPC server sends RST_STREAM after trailers if client had not yet
  // half-closed. It is ok for the client to reset the stream in this case as well.
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  // Compliant gRPC server will reset the stream if it half-closes before the client.
  stream->sendServerReset();
  dispatcher_helper_.runDispatcher();

  // The client resets the stream in this case.
  if (clientType() == ClientType::EnvoyGrpc) {
    // Envoy gRPC based AsyncGrpcClient also increments a counter.
    EXPECT_EQ(
        cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_tx_reset_.value(), 1);
  }
  stream->waitForReset();
}

// A simple request-reply stream, "x-envoy-internal" and `x-forward-for` headers
// are removed due to grpc service configuration.
TEST_P(GrpcClientIntegrationTest, BasicStreamRemoveInternalHeaders) {
  // "x-envoy-internal" and `x-forward-for` headers are only available on Envoy gRPC path.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  skip_envoy_headers_ = true;
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// A simple request-reply stream, "x-envoy-internal" and `x-forward-for` headers
// are removed due to per stream options which overrides the gRPC service configuration.
TEST_P(GrpcClientIntegrationTest, BasicStreamRemoveInternalHeadersWithStreamOption) {
  // "x-envoy-internal" and `x-forward-for` headers are only available on Envoy gRPC path.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  send_internal_header_stream_option_ = false;
  send_xff_header_stream_option_ = false;
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that a simple request-reply stream works with bytes metering in Envoy gRPC.
TEST_P(GrpcClientIntegrationTest, BasicStreamWithBytesMeter) {
  // Currently, only Envoy gRPC's bytes metering is based on the bytes meter in Envoy.
  // Therefore, skip the test for google gRPC.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  // The check in this test is based on HTTP2 codec logic (i.e., including H2_FRAME_HEADER_SIZE).
  // Skip this test if default protocol of this integration test is no longer HTTP2.
  if (fake_upstream_config_.upstream_protocol_ != Http::CodecType::HTTP2) {
    return;
  }
  initialize();
  auto stream = createStream(empty_metadata_);

  // Create the send request.
  helloworld::HelloRequest request_msg;
  request_msg.set_name(HELLO_REQUEST);

  RequestArgs request_args;
  request_args.request = &request_msg;
  stream->sendRequest(request_args);
  stream->sendServerInitialMetadata(empty_metadata_);

  auto send_buf = Common::serializeMessage(request_msg);
  Common::prependGrpcFrameHeader(*send_buf);

  auto upstream_meter = stream->grpc_stream_->streamInfo().getUpstreamBytesMeter();
  uint64_t total_bytes_sent = upstream_meter->wireBytesSent();
  uint64_t header_bytes_sent = upstream_meter->headerBytesSent();
  uint64_t decompressed_header_bytes_sent = upstream_meter->decompressedHeaderBytesSent();
  // Verify the number of sent bytes that is tracked in stream info equals to the length of
  // request buffer.
  // Note, in HTTP2 codec, H2_FRAME_HEADER_SIZE is always included in bytes meter so we need to
  // account for it in the check here as well.
  EXPECT_EQ(total_bytes_sent - header_bytes_sent,
            send_buf->length() + Http::Http2::H2_FRAME_HEADER_SIZE);
  EXPECT_GE(decompressed_header_bytes_sent, header_bytes_sent);

  stream->sendReply(/*check_response_size=*/true);
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
}

// Validate that a client destruction with open streams cleans up appropriately.
TEST_P(GrpcClientIntegrationTest, ClientDestruct) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  grpc_client_.reset();
}

// Validate that a simple request-reply unary RPC works.
TEST_P(GrpcClientIntegrationTest, BasicRequest) {
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that multiple streams work.
TEST_P(GrpcClientIntegrationTest, MultiStream) {
  initialize();
  auto stream_0 = createStream(empty_metadata_);
  auto stream_1 = createStream(empty_metadata_);
  stream_0->sendRequest();
  stream_1->sendRequest();
  // Access stream info to make sure it is present.
  if (std::get<1>(GetParam()) == ClientType::EnvoyGrpc) {
    envoy::config::core::v3::Metadata m;
    (*m.mutable_filter_metadata())["com.foo.bar"] = {};
    EXPECT_THAT(stream_0->grpc_stream_.streamInfo().dynamicMetadata(), ProtoEq(m));
    EXPECT_THAT(stream_1->grpc_stream_.streamInfo().dynamicMetadata(), ProtoEq(m));
  }
  stream_0->sendServerInitialMetadata(empty_metadata_);
  stream_0->sendReply();
  stream_1->sendServerTrailers(Status::WellKnownGrpcStatus::Unavailable, "", empty_metadata_, true);
  stream_0->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that multiple streams work with bytes metering in Envoy gRPC.
TEST_P(GrpcClientIntegrationTest, MultiStreamWithBytesMeter) {
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  // The check in this test is based on HTTP2 codec logic (i.e., including H2_FRAME_HEADER_SIZE).
  // Skip this test if default protocol of this integration test is no longer HTTP2.
  if (fake_upstream_config_.upstream_protocol_ != Http::CodecType::HTTP2) {
    return;
  }
  initialize();
  auto stream_0 = createStream(empty_metadata_);
  auto stream_1 = createStream(empty_metadata_);
  // Create the send request.
  helloworld::HelloRequest request_msg;
  request_msg.set_name(HELLO_REQUEST);

  RequestArgs request_args;
  request_args.request = &request_msg;
  stream_0->sendRequest(request_args);
  stream_1->sendRequest(request_args);

  auto send_buf = Common::serializeMessage(request_msg);
  Common::prependGrpcFrameHeader(*send_buf);

  // Access stream info to make sure it is present.
  envoy::config::core::v3::Metadata m;
  (*m.mutable_filter_metadata())["com.foo.bar"] = {};
  EXPECT_THAT(stream_0->grpc_stream_.streamInfo().dynamicMetadata(), ProtoEq(m));
  EXPECT_THAT(stream_1->grpc_stream_.streamInfo().dynamicMetadata(), ProtoEq(m));

  auto upstream_meter_0 = stream_0->grpc_stream_->streamInfo().getUpstreamBytesMeter();
  uint64_t total_bytes_sent = upstream_meter_0->wireBytesSent();
  uint64_t header_bytes_sent = upstream_meter_0->headerBytesSent();
  uint64_t decompressed_header_bytes_sent = upstream_meter_0->decompressedHeaderBytesSent();
  EXPECT_EQ(total_bytes_sent - header_bytes_sent,
            send_buf->length() + Http::Http2::H2_FRAME_HEADER_SIZE);
  EXPECT_GE(decompressed_header_bytes_sent, header_bytes_sent);

  auto upstream_meter_1 = stream_1->grpc_stream_->streamInfo().getUpstreamBytesMeter();
  uint64_t total_bytes_sent_1 = upstream_meter_1->wireBytesSent();
  uint64_t header_bytes_sent_1 = upstream_meter_1->headerBytesSent();
  uint64_t decompressed_header_bytes_sent_1 = upstream_meter_1->decompressedHeaderBytesSent();
  EXPECT_EQ(total_bytes_sent_1 - header_bytes_sent_1,
            send_buf->length() + Http::Http2::H2_FRAME_HEADER_SIZE);
  EXPECT_GE(decompressed_header_bytes_sent_1, header_bytes_sent_1);

  stream_0->sendServerInitialMetadata(empty_metadata_);
  stream_0->sendReply(true);
  stream_1->sendServerTrailers(Status::WellKnownGrpcStatus::Unavailable, "", empty_metadata_, true);
  stream_0->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that multiple request-reply unary RPCs works.
TEST_P(GrpcClientIntegrationTest, MultiRequest) {
  initialize();
  auto request_0 = createRequest(empty_metadata_);
  auto request_1 = createRequest(empty_metadata_);
  request_1->sendReply();
  request_0->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that a non-200 HTTP status results in the expected gRPC error.
TEST_P(GrpcClientIntegrationTest, HttpNon200Status) {
  initialize();
  for (const auto http_response_status : {400, 401, 403, 404, 429, 431}) {
    auto stream = createStream(empty_metadata_);
    const Http::TestResponseHeaderMapImpl reply_headers{
        {":status", std::to_string(http_response_status)}};
    stream->expectInitialMetadata(empty_metadata_);
    stream->expectTrailingMetadata(empty_metadata_);
    // Translate status per
    // // https://github.com/grpc/grpc/blob/master/doc/http-grpc-status-mapping.md
    stream->expectGrpcStatus(Utility::httpToGrpcStatus(http_response_status));
    stream->fake_stream_->encodeHeaders(reply_headers, true);
    dispatcher_helper_.runDispatcher();
  }
}

// Validate that a non-200 HTTP status results in fallback to grpc-status.
TEST_P(GrpcClientIntegrationTest, GrpcStatusFallback) {
  initialize();
  auto stream = createStream(empty_metadata_);
  const Http::TestResponseHeaderMapImpl reply_headers{
      {":status", "404"},
      {"grpc-status", std::to_string(enumToInt(Status::WellKnownGrpcStatus::PermissionDenied))},
      {"grpc-message", "error message"}};
  stream->expectInitialMetadata(empty_metadata_);
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::PermissionDenied);
  stream->fake_stream_->encodeHeaders(reply_headers, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that a HTTP-level reset is handled as an INTERNAL gRPC error.
TEST_P(GrpcClientIntegrationTest, HttpReset) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  dispatcher_helper_.runDispatcher();
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::Internal);
  stream->fake_stream_->encodeResetStream();
  dispatcher_helper_.runDispatcher();
}

// Validate that a reply with bad gRPC framing (compressed frames with Envoy
// client) is handled as an INTERNAL gRPC error.
TEST_P(GrpcClientIntegrationTest, BadReplyGrpcFraming) {
  initialize();
  // Only testing behavior of Envoy client, since Google client handles
  // compressed frames.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::Internal);
  Buffer::OwnedImpl reply_buffer("\xde\xad\xbe\xef\x00", 5);
  stream->fake_stream_->encodeData(reply_buffer, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that a reply that exceeds gRPC maximum frame size is handled as an RESOURCE_EXHAUSTED
// gRPC error.
TEST_P(GrpcClientIntegrationTest, BadReplyOverGrpcFrameLimit) {
  // Only testing behavior of Envoy client, since `max_receive_message_length` configuration is
  // added to Envoy-gRPC only.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);

  helloworld::HelloReply reply;
  reply.set_message("HelloWorld");

  initialize(/*envoy_grpc_max_recv_msg_length=*/2);

  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::ResourceExhausted);
  auto serialized_response = Grpc::Common::serializeToGrpcFrame(reply);
  stream->fake_stream_->encodeData(*serialized_response, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that custom channel args can be set on the Google gRPC client.
//
TEST_P(GrpcClientIntegrationTest, CustomChannelArgs) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  channel_args_.emplace_back("grpc.primary_user_agent", "test_agent");
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
  EXPECT_THAT(stream_headers_->get_("user-agent"), testing::HasSubstr("test_agent"));
}

// Validate that a reply with bad protobuf is handled as an INTERNAL gRPC error.
TEST_P(GrpcClientIntegrationTest, BadReplyProtobuf) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::Internal);
  Buffer::OwnedImpl reply_buffer("\x00\x00\x00\x00\x02\xff\xff", 7);
  stream->fake_stream_->encodeData(reply_buffer, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that a reply with bad protobuf is handled as an INTERNAL gRPC error.
TEST_P(GrpcClientIntegrationTest, BadRequestReplyProtobuf) {
  initialize();
  auto request = createRequest(empty_metadata_);
  request->fake_stream_->startGrpcStream();
  EXPECT_CALL(*request->child_span_, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("0")));
  EXPECT_CALL(*request, onFailure(Status::Internal, "", _)).WillExitIfNeeded();
  EXPECT_CALL(*request->child_span_, finishSpan());
  dispatcher_helper_.setStreamEventPending();
  Buffer::OwnedImpl reply_buffer("\x00\x00\x00\x00\x02\xff\xff", 7);
  Common::prependGrpcFrameHeader(reply_buffer);
  request->fake_stream_->encodeData(reply_buffer, false);
  request->fake_stream_->finishGrpcStream(Grpc::Status::Ok);
  dispatcher_helper_.runDispatcher();
}

// Validate that an out-of-range gRPC status is handled as an INVALID_CODE gRPC
// error.
TEST_P(GrpcClientIntegrationTest, OutOfRangeGrpcStatus) {
  initialize();
  // TODO(htuch): there is an UBSAN issue with Google gRPC client library
  // handling of out-of-range status codes, see
  // https://circleci.com/gh/envoyproxy/envoy/20234?utm_campaign=vcs-integration-link&utm_medium=referral&utm_source=github-build-link
  // Need to fix this issue upstream first.
  SKIP_IF_GRPC_CLIENT(ClientType::GoogleGrpc);
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  EXPECT_CALL(*stream, onReceiveTrailingMetadata_(_)).WillExitIfNeeded();
  dispatcher_helper_.setStreamEventPending();
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::InvalidCode);
  const Http::TestResponseTrailerMapImpl reply_trailers{{"grpc-status", std::to_string(0x1337)}};
  stream->fake_stream_->encodeTrailers(reply_trailers);
  dispatcher_helper_.runDispatcher();
}

// Validate that a missing gRPC status is handled as an UNKNOWN gRPC error.
TEST_P(GrpcClientIntegrationTest, MissingGrpcStatus) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  EXPECT_CALL(*stream, onReceiveTrailingMetadata_(_)).WillExitIfNeeded();
  dispatcher_helper_.setStreamEventPending();
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::Unknown);
  const Http::TestResponseTrailerMapImpl reply_trailers{{"some", "other header"}};
  stream->fake_stream_->encodeTrailers(reply_trailers);
  dispatcher_helper_.runDispatcher();
}

// Validate that a reply terminated without trailers is handled as a gRPC error.
TEST_P(GrpcClientIntegrationTest, ReplyNoTrailers) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  helloworld::HelloReply reply;
  reply.set_message(HELLO_REPLY);
  EXPECT_CALL(*stream, onReceiveMessage_(HelloworldReplyEq(HELLO_REPLY))).WillExitIfNeeded();
  dispatcher_helper_.setStreamEventPending();
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::InvalidCode);
  auto serialized_response = Grpc::Common::serializeToGrpcFrame(reply);
  stream->fake_stream_->encodeData(*serialized_response, true);
  stream->fake_stream_->encodeResetStream();
  dispatcher_helper_.runDispatcher();
}

// Validate that sending client initial metadata works with the runtime guard enabled:
// Base64-encoded "-bin" values from GrpcService.initial_metadata, tracer injectContext (both
// unpadded and padded Base64 starting with \x00\x00), and onCreateInitialMetadata are sent
// single-encoded on the wire, invalid Base64 falls back cleanly, and non-"-bin" headers are
// untouched.
TEST_P(GrpcClientIntegrationTest, StreamClientInitialMetadata) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-binary-metadata-bin"),
                                              "5L2g5aW977yM5LiW55WM44CC");
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-padded-bin"),
                                              "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("plain-base64-looking"),
                                              "AAABAgM=");
  expected_service_wide_initial_metadata_ = TestMetadata{
      {Http::LowerCaseString("static-binary-metadata-bin"), "5L2g5aW977yM5LiW55WM44CC"},
      {Http::LowerCaseString("static-padded-bin"),
       // libgrpc strips trailing '=' padding when re-encoding "-bin" headers on the wire.
       clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                             : "44GT44KT44Gr44Gh44GvIOS4lueVjA"},
      {Http::LowerCaseString("plain-base64-looking"), "AAABAgM="},
  };
  initialize();

  // Unpadded Base64 of 29 bytes starting with \x00\x00, and padded Base64 of \x00\x00\x01\x02\x03.
  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";
  constexpr absl::string_view kUnpaddedRefKeyBin = "AAABAgM";

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        // Use custom "-bin" trace keys rather than "grpc-trace-bin" because some gRPC builds
        // register a client Census filter that overwrites "grpc-trace-bin" on live channels.
        trace_context.set("x-trace-bin", kUnpaddedTraceBin);
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  const TestMetadata initial_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("baz"), "blah"},
      {Http::LowerCaseString("-bin"), "AAABAgM="},
      {Http::LowerCaseString("hello-world-in-japanese-bin"), "44GT44KT44Gr44Gh44GvIOS4lueVjA=="},
      {Http::LowerCaseString("trailing-comma-bin"), "AAAB,"},
      {Http::LowerCaseString("comma-ows-bin"), "AAAB , AAAC"},
      {Http::LowerCaseString("only-comma-bin"), ","},
      {Http::LowerCaseString("short-pad-bin"), "AA="},
      {Http::LowerCaseString("extra-pad-bin"), "AAAB=="},
      {Http::LowerCaseString("invalid-base64-bin"), "not!base64"},
      {Http::LowerCaseString("whitespace-bin"), "hello world"},
      {Http::LowerCaseString("bad-padbits-bin"), "Zh=="},
  };
  auto stream = createStream(
      initial_metadata,
      TestMetadata{{Http::LowerCaseString("foo"), "bar"},
                   {Http::LowerCaseString("baz"), "blah"},
                   // Bare "-bin" (length 4) is NOT treated as binary metadata by Envoy or libgrpc's
                   // metadata validator (grpc_key_is_binary_header requires length >= 5), so
                   // GoogleGrpc must not Base64-decode "AAABAgM=" into NUL bytes (which libgrpc
                   // would reject). Libgrpc's chttp2 hpack_encoder still checks EndsWith("-bin")
                   // on the wire, so GoogleGrpc emits Base64("AAABAgM=") while EnvoyGrpc forwards
                   // "AAABAgM=" verbatim.
                   {Http::LowerCaseString("-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "AAABAgM=" : "QUFBQkFnTT0"},
                   {Http::LowerCaseString("hello-world-in-japanese-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                                          : "44GT44KT44Gr44Gh44GvIOS4lueVjA"},
                   {Http::LowerCaseString("short-pad-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "AA=" : "QUE9"},
                   {Http::LowerCaseString("extra-pad-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "AAAB==" : "QUFBQj09"},
                   {Http::LowerCaseString("x-trace-bin"), std::string(kUnpaddedTraceBin)},
                   {Http::LowerCaseString("x-trace-refkey-bin"),
                    clientType() == ClientType::EnvoyGrpc ? std::string(kPaddedRefKeyBin)
                                                          : std::string(kUnpaddedRefKeyBin)},
                   {Http::LowerCaseString("invalid-base64-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "not!base64" : "bm90IWJhc2U2NA"},
                   {Http::LowerCaseString("whitespace-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "hello world" : "aGVsbG8gd29ybGQ"},
                   {Http::LowerCaseString("bad-padbits-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "Zh==" : "Wmg9PQ"}},
      &parent_span);

  // Verify empty segments in comma-joined "-bin" values: EnvoyGrpc forwards the single
  // comma-delimited header verbatim, while GoogleGrpc emits separate HTTP/2 header entries
  // (including the empty binary values) rather than falling back to encoding literal commas.
  const auto trailing_comma = stream_headers_->get(Http::LowerCaseString("trailing-comma-bin"));
  const auto comma_ows = stream_headers_->get(Http::LowerCaseString("comma-ows-bin"));
  const auto only_comma = stream_headers_->get(Http::LowerCaseString("only-comma-bin"));
  if (clientType() == ClientType::EnvoyGrpc) {
    ASSERT_EQ(trailing_comma.size(), 1);
    EXPECT_EQ(trailing_comma[0]->value().getStringView(), "AAAB,");
    ASSERT_EQ(comma_ows.size(), 1);
    EXPECT_EQ(comma_ows[0]->value().getStringView(), "AAAB , AAAC");
    ASSERT_EQ(only_comma.size(), 1);
    EXPECT_EQ(only_comma[0]->value().getStringView(), ",");
  } else {
    ASSERT_EQ(trailing_comma.size(), 2);
    EXPECT_EQ(trailing_comma[0]->value().getStringView(), "AAAB");
    EXPECT_EQ(trailing_comma[1]->value().getStringView(), "");
    ASSERT_EQ(comma_ows.size(), 2);
    EXPECT_EQ(comma_ows[0]->value().getStringView(), "AAAB");
    EXPECT_EQ(comma_ows[1]->value().getStringView(), "AAAC");
    ASSERT_EQ(only_comma.size(), 2);
    EXPECT_EQ(only_comma[0]->value().getStringView(), "");
    EXPECT_EQ(only_comma[1]->value().getStringView(), "");
  }

  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_, true);
  dispatcher_helper_.runDispatcher();
}

// Validate legacy stream initial metadata behavior when the runtime guard is disabled:
// initial_metadata and onCreateInitialMetadata "-bin" headers are encoded from raw bytes on the
// wire.
TEST_P(GrpcClientIntegrationTest, StreamClientInitialMetadataLegacyGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-binary-metadata-bin"),
                                              "你好，世界。");
  expected_service_wide_initial_metadata_ = TestMetadata{
      {Http::LowerCaseString("static-binary-metadata-bin"), "5L2g5aW977yM5LiW55WM44CC"},
  };
  initialize();

  const TestMetadata initial_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("baz"), "blah"},
      {Http::LowerCaseString("hello-world-in-japanese-bin"), "こんにちは 世界"},
  };
  auto stream = createStream(
      initial_metadata,
      TestMetadata{{Http::LowerCaseString("foo"), "bar"},
                   {Http::LowerCaseString("baz"), "blah"},
                   {Http::LowerCaseString("hello-world-in-japanese-bin"),
                    // Google base64 encoding doesn't do padding.
                    clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                                          : "44GT44KT44Gr44Gh44GvIOS4lueVjA"}});

  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that sending client initial metadata works on unary requests with the runtime guard
// enabled, including tracer-injected "-bin" headers, Base64-encoded initial_metadata /
// onCreateInitialMetadata, invalid Base64 fallback, and untouched non-"-bin" headers.
TEST_P(GrpcClientIntegrationTest, RequestClientInitialMetadata) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-binary-metadata-bin"),
                                              "5L2g5aW977yM5LiW55WM44CC");
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-padded-bin"),
                                              "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("plain-base64-looking"),
                                              "AAABAgM=");
  expected_service_wide_initial_metadata_ = TestMetadata{
      {Http::LowerCaseString("static-binary-metadata-bin"), "5L2g5aW977yM5LiW55WM44CC"},
      {Http::LowerCaseString("static-padded-bin"),
       clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                             : "44GT44KT44Gr44Gh44GvIOS4lueVjA"},
      {Http::LowerCaseString("plain-base64-looking"), "AAABAgM="},
  };
  initialize();

  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";
  constexpr absl::string_view kUnpaddedRefKeyBin = "AAABAgM";

  const TestMetadata initial_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("baz"), "blah"},
      {Http::LowerCaseString("hello-world-in-japanese-bin"), "44GT44KT44Gr44Gh44GvIOS4lueVjA=="},
      {Http::LowerCaseString("invalid-base64-bin"), "not!base64"},
  };
  auto request = createRequest(
      initial_metadata, /*expect_upstream_request=*/true,
      TestMetadata{{Http::LowerCaseString("foo"), "bar"},
                   {Http::LowerCaseString("baz"), "blah"},
                   {Http::LowerCaseString("hello-world-in-japanese-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                                          : "44GT44KT44Gr44Gh44GvIOS4lueVjA"},
                   {Http::LowerCaseString("x-trace-bin"), std::string(kUnpaddedTraceBin)},
                   {Http::LowerCaseString("x-trace-refkey-bin"),
                    clientType() == ClientType::EnvoyGrpc ? std::string(kPaddedRefKeyBin)
                                                          : std::string(kUnpaddedRefKeyBin)},
                   {Http::LowerCaseString("invalid-base64-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "not!base64" : "bm90IWJhc2U2NA"}},
      [kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                            const Tracing::UpstreamContext&) {
        trace_context.set("x-trace-bin", kUnpaddedTraceBin);
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate legacy unary request initial metadata behavior when the runtime guard is disabled:
// initial_metadata and onCreateInitialMetadata "-bin" headers are encoded from raw bytes on the
// wire.
TEST_P(GrpcClientIntegrationTest, RequestClientInitialMetadataLegacyGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("static-binary-metadata-bin"),
                                              "你好，世界。");
  expected_service_wide_initial_metadata_ = TestMetadata{
      {Http::LowerCaseString("static-binary-metadata-bin"), "5L2g5aW977yM5LiW55WM44CC"},
  };
  initialize();

  const TestMetadata initial_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("hello-world-in-japanese-bin"), "こんにちは 世界"},
  };
  auto request = createRequest(
      initial_metadata, /*expect_upstream_request=*/true,
      TestMetadata{{Http::LowerCaseString("foo"), "bar"},
                   {Http::LowerCaseString("hello-world-in-japanese-bin"),
                    clientType() == ClientType::EnvoyGrpc ? "44GT44KT44Gr44Gh44GvIOS4lueVjA=="
                                                          : "44GT44KT44Gr44Gh44GvIOS4lueVjA"}});
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that setting service-wide client initial metadata works.
TEST_P(GrpcClientIntegrationTest, RequestServiceWideInitialMetadata) {
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("foo"), "bar");
  service_wide_initial_metadata_.emplace_back(Http::LowerCaseString("baz"), "blah");
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that receiving server initial metadata works.
// And -bin headers stay encoded.
TEST_P(GrpcClientIntegrationTest, ServerInitialMetadata) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  const TestMetadata initial_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("baz"), "blah"},
      {Http::LowerCaseString("-bin"), "AAABAgM="},
      {Http::LowerCaseString("hello-world-in-japanese-bin"),
       "44GT44KT44Gr44Gh44GvIOS4lueVjA==" /*"こんにちは 世界"*/},
  };
  stream->sendServerInitialMetadata(initial_metadata);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validates that receiving server trailing metadata works.
TEST_P(GrpcClientIntegrationTest, ServerTrailingMetadata) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendRequest();
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  const TestMetadata trailing_metadata = {
      {Http::LowerCaseString("foo"), "bar"},
      {Http::LowerCaseString("hello-world-in-japanese-bin"), "44GT44KT44Gr44Gh44GvIOS4lueVjA=="},
      {Http::LowerCaseString("baz"), "blah"},
  };
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", trailing_metadata,
                             /*trailers_only=*/false);
  dispatcher_helper_.runDispatcher();
}

// Validate that a trailers-only response is handled for streams.
TEST_P(GrpcClientIntegrationTest, StreamTrailersOnly) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_, true);
  dispatcher_helper_.runDispatcher();
}

// Validate that a trailers-only response is handled for requests, where it is
// an error.
TEST_P(GrpcClientIntegrationTest, RequestTrailersOnly) {
  initialize();
  auto request = createRequest(empty_metadata_);
  const Http::TestResponseTrailerMapImpl reply_headers{{":status", "200"}, {"grpc-status", "0"}};
  EXPECT_CALL(*request->child_span_, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("0")));
  EXPECT_CALL(*request->child_span_,
              setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*request, onFailure(Status::Internal, "", _)).WillExitIfNeeded();
  dispatcher_helper_.setStreamEventPending();
  EXPECT_CALL(*request->child_span_, finishSpan());
  request->fake_stream_->encodeTrailers(reply_headers);
  dispatcher_helper_.runDispatcher();
}

// Validate that a trailers RESOURCE_EXHAUSTED reply is handled.
TEST_P(GrpcClientIntegrationTest, ResourceExhaustedError) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  dispatcher_helper_.runDispatcher();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::ResourceExhausted, "error message",
                             empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that a trailers Unauthenticated reply is handled.
TEST_P(GrpcClientIntegrationTest, UnauthenticatedError) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Unauthenticated, "error message",
                             empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that a trailers reply is still handled even if a grpc status code larger than
// MaximumKnown, is handled.
TEST_P(GrpcClientIntegrationTest, MaximumKnownPlusOne) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendServerTrailers(
      static_cast<Status::GrpcStatus>(Status::WellKnownGrpcStatus::MaximumKnown + 1),
      "error message", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that we can continue to receive after a local close.
TEST_P(GrpcClientIntegrationTest, ReceiveAfterLocalClose) {
  initialize();
  auto stream = createStream(empty_metadata_);

  RequestArgs request_args;
  request_args.end_stream = true;
  stream->sendRequest(request_args);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that reset() doesn't explode on a half-closed stream (local).
TEST_P(GrpcClientIntegrationTest, ResetAfterCloseLocal) {
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->grpc_stream_->closeStream();
  ASSERT_TRUE(stream->fake_stream_->waitForEndStream(dispatcher_helper_.dispatcher_));
  stream->grpc_stream_->resetStream();
  dispatcher_helper_.dispatcher_.run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_TRUE(stream->fake_stream_->waitForReset());
}

// Validate that request cancel() works.
TEST_P(GrpcClientIntegrationTest, CancelRequest) {
  initialize();
  auto request = createRequest(empty_metadata_);
  EXPECT_CALL(*request->child_span_,
              setTag(Eq(Tracing::Tags::get().Status), Eq(Tracing::Tags::get().Canceled)));
  EXPECT_CALL(*request->child_span_, finishSpan());
  request->grpc_request_->cancel();
  dispatcher_helper_.dispatcher_.run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_TRUE(request->fake_stream_->waitForReset());
}

class EnvoyGrpcRetryBufferLimitTest
    : public EnvoyGrpcClientIntegrationParamTest,
      public GrpcClientIntegrationTestBase<Event::TestRealTimeSystem> {
public:
  Network::Address::IpVersion getIpVersion() const override {
    return EnvoyGrpcClientIntegrationParamTest::ipVersion();
  }
  ClientType getClientType() const override {
    return EnvoyGrpcClientIntegrationParamTest::clientType();
  }

  void initializeWithRetry(uint32_t per_stream_buffer_limit_bytes) {
    ON_CALL(server_factory_context_.runtime_loader_.snapshot_,
            featureEnabled("upstream.use_retry", 100))
        .WillByDefault(Return(true));
    envoy::config::core::v3::RetryPolicy retry_policy;
    retry_policy.set_retry_on("5xx");
    retry_policy.mutable_num_retries()->set_value(1);
    *retry_policy.mutable_retry_back_off()->mutable_base_interval() =
        Protobuf::util::TimeUtil::MillisecondsToDuration(10);
    retry_policy_ = retry_policy;
    per_stream_buffer_limit_bytes_ = per_stream_buffer_limit_bytes;
    buffer_body_for_retry_stream_option_ = true;
    initialize();
  }

  // Sends a message larger than the default 64 KiB async client buffer limit, then fails the
  // upstream stream with a 503.
  HelloworldStreamPtr sendLargeMessageAndFail(helloworld::HelloRequest& request_msg) {
    auto stream = createStream(empty_metadata_);
    request_msg.set_name(std::string(128 * 1024, 'a'));
    RequestArgs request_args;
    request_args.request = &request_msg;
    stream->sendRequest(request_args);
    stream->fake_stream_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);
    return stream;
  }

  Upstream::ClusterTrafficStats& trafficStats() {
    return *cm_.thread_local_cluster_.cluster_.info_->trafficStats();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, EnvoyGrpcRetryBufferLimitTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         EnvoyGrpcClientIntegrationParamTest::protocolTestParamsToString);

// Validate that a stream that sent more than the default buffer limit is retried with the complete
// message when per_stream_buffer_limit_bytes is above the amount sent.
TEST_P(EnvoyGrpcRetryBufferLimitTest, StreamRetriedWithinRetryBufferLimit) {
  initializeWithRetry(1024 * 1024);
  helloworld::HelloRequest request_msg;
  auto stream = sendLargeMessageAndFail(request_msg);

  fake_streams_.emplace_back();
  ASSERT_TRUE(fake_connection_->waitForNewStream(*dispatcher_, fake_streams_.back()));
  stream->fake_stream_ = fake_streams_.back().get();
  helloworld::HelloRequest received_msg;
  ASSERT_TRUE(stream->fake_stream_->waitForGrpcMessage(*dispatcher_, received_msg));
  EXPECT_THAT(request_msg, ProtoEq(received_msg));

  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();

  EXPECT_EQ(1U, trafficStats().upstream_rq_retry_.value());
  EXPECT_EQ(0U, trafficStats().retry_or_shadow_abandoned_.value());
}

// Validate that without per_stream_buffer_limit_bytes, a stream that sent more than the default
// buffer limit gives up on retries and the upstream failure is returned.
TEST_P(EnvoyGrpcRetryBufferLimitTest, StreamNotRetriedAboveDefaultBufferLimit) {
  initializeWithRetry(0);
  helloworld::HelloRequest request_msg;
  auto stream = sendLargeMessageAndFail(request_msg);

  stream->expectInitialMetadata(empty_metadata_);
  stream->expectTrailingMetadata(empty_metadata_);
  stream->expectGrpcStatus(Status::WellKnownGrpcStatus::Unavailable);
  dispatcher_helper_.runDispatcher();

  EXPECT_EQ(0U, trafficStats().upstream_rq_retry_.value());
  EXPECT_EQ(1U, trafficStats().retry_or_shadow_abandoned_.value());
}

// Parameterize the loopback test server socket address and gRPC client type.
INSTANTIATE_TEST_SUITE_P(SslIpVersionsClientType, GrpcSslClientIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         GrpcClientIntegrationParamTest::protocolTestParamsToString);

// Validate that a simple request-reply unary RPC works with SSL.
TEST_P(GrpcSslClientIntegrationTest, BasicSslRequest) {
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that a simple request-reply unary RPC works with SSL + client certs.
TEST_P(GrpcSslClientIntegrationTest, BasicSslRequestWithClientCert) {
  use_client_cert_ = true;
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate TLS version mismatch between the client and the server.
TEST_P(GrpcSslClientIntegrationTest, BasicSslRequestHandshakeFailure) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.google_grpc_disable_tls_13", "true"}});
  use_server_tls_13_ = true;
  initialize();
  auto request = createRequest(empty_metadata_, false);
  EXPECT_CALL(*request->child_span_, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("13")));
  EXPECT_CALL(*request->child_span_,
              setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*request, onFailure(Status::Internal, "", _)).WillOnce([this]() {
    dispatcher_helper_.dispatcher_.exit();
  });
  EXPECT_CALL(*request->child_span_, finishSpan());
  FakeRawConnectionPtr fake_connection;
  ASSERT_TRUE(fake_upstream_->waitForRawConnection(fake_connection));
  if (fake_connection->connected()) {
    ASSERT_TRUE(fake_connection->waitForDisconnect());
  }
  dispatcher_helper_.dispatcher_.run(Event::Dispatcher::RunType::Block);
}

#ifdef ENVOY_GOOGLE_GRPC
// AccessToken credential validation tests.
class GrpcAccessTokenClientIntegrationTest : public GrpcSslClientIntegrationTest {
public:
  void expectExtraHeaders(FakeStream& fake_stream) override {
    AssertionResult result = fake_stream.waitForHeadersComplete();
    RELEASE_ASSERT(result, result.message());
    const auto auth_headers = fake_stream.headers().get(Http::LowerCaseString("authorization"));
    if (!access_token_value_.empty()) {
      EXPECT_EQ("Bearer " + access_token_value_, auth_headers[0]->value().getStringView());
    }
    if (!access_token_value_2_.empty()) {
      EXPECT_EQ("Bearer " + access_token_value_2_, auth_headers[1]->value().getStringView());
    }
  }

  envoy::config::core::v3::GrpcService createGoogleGrpcConfig() override {
    auto config = GrpcClientIntegrationTest::createGoogleGrpcConfig();
    auto* google_grpc = config.mutable_google_grpc();
    google_grpc->set_credentials_factory_name(credentials_factory_name_);
    auto* ssl_creds = google_grpc->mutable_channel_credentials()->mutable_ssl_credentials();
    ssl_creds->mutable_root_certs()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcacert.pem"));
    google_grpc->add_call_credentials()->set_access_token(access_token_value_);
    if (!access_token_value_2_.empty()) {
      google_grpc->add_call_credentials()->set_access_token(access_token_value_2_);
    }
    if (!refresh_token_value_.empty()) {
      google_grpc->add_call_credentials()->set_google_refresh_token(refresh_token_value_);
    }
    return config;
  }

  std::string access_token_value_;
  std::string access_token_value_2_;
  std::string refresh_token_value_;
  std::string credentials_factory_name_;
};

// Parameterize the loopback test server socket address and gRPC client type.
INSTANTIATE_TEST_SUITE_P(SslIpVersionsClientType, GrpcAccessTokenClientIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         GrpcClientIntegrationParamTest::protocolTestParamsToString);

// Validate that a simple request-reply unary RPC works with AccessToken auth.
TEST_P(GrpcAccessTokenClientIntegrationTest, AccessTokenAuthRequest) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  access_token_value_ = "accesstokenvalue";
  credentials_factory_name_ = "envoy.grpc_credentials.access_token_example";
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that a simple request-reply stream RPC works with AccessToken auth..
TEST_P(GrpcAccessTokenClientIntegrationTest, AccessTokenAuthStream) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  access_token_value_ = "accesstokenvalue";
  credentials_factory_name_ = "envoy.grpc_credentials.access_token_example";
  initialize();
  auto stream = createStream(empty_metadata_);
  stream->sendServerInitialMetadata(empty_metadata_);
  stream->sendRequest();
  stream->sendReply();
  stream->sendServerTrailers(Status::WellKnownGrpcStatus::Ok, "", empty_metadata_);
  dispatcher_helper_.runDispatcher();
}

// Validate that multiple access tokens are accepted
TEST_P(GrpcAccessTokenClientIntegrationTest, MultipleAccessTokens) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  access_token_value_ = "accesstokenvalue";
  access_token_value_2_ = "accesstokenvalue2";
  credentials_factory_name_ = "envoy.grpc_credentials.access_token_example";
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that extra params are accepted
TEST_P(GrpcAccessTokenClientIntegrationTest, ExtraCredentialParams) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  access_token_value_ = "accesstokenvalue";
  refresh_token_value_ = "refreshtokenvalue";
  credentials_factory_name_ = "envoy.grpc_credentials.access_token_example";
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that no access token still works
TEST_P(GrpcAccessTokenClientIntegrationTest, NoAccessTokens) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  credentials_factory_name_ = "envoy.grpc_credentials.access_token_example";
  initialize();
  auto request = createRequest(empty_metadata_);
  request->sendReply();
  dispatcher_helper_.runDispatcher();
}

// Validate that an unknown credentials factory name throws an EnvoyException
TEST_P(GrpcAccessTokenClientIntegrationTest, InvalidCredentialFactory) {
  SKIP_IF_GRPC_CLIENT(ClientType::EnvoyGrpc);
  credentials_factory_name_ = "unknown";
  EXPECT_THROW_WITH_MESSAGE(initialize(), EnvoyException,
                            "Unknown google grpc credentials factory: unknown");
}

#endif

} // namespace
} // namespace Grpc
} // namespace Envoy
