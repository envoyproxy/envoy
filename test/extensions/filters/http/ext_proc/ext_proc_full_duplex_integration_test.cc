// Changing the default behavior of ext_proc is generally not allowed. While you may add tests, you
// generally should not change or remove existing tests.

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/trace/v3/opentelemetry.pb.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/http/ext_proc/v3/ext_proc.pb.h"
#include "envoy/extensions/filters/http/set_metadata/v3/set_metadata.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/network/address.h"
#include "envoy/service/ext_proc/v3/external_processor.pb.h"
#include "envoy/type/v3/http_status.pb.h"

#include "source/common/json/json_loader.h"
#include "source/extensions/filters/http/ext_proc/config.h"
#include "source/extensions/filters/http/ext_proc/ext_proc.h"
#include "source/extensions/filters/http/ext_proc/on_processing_response.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/common/http/common.h"
#include "test/extensions/filters/http/ext_proc/ext_proc_integration_common.h"
#include "test/extensions/filters/http/ext_proc/logging_test_filter.pb.h"
#include "test/extensions/filters/http/ext_proc/logging_test_filter.pb.validate.h"
#include "test/extensions/filters/http/ext_proc/tracer_test_filter.pb.h"
#include "test/extensions/filters/http/ext_proc/tracer_test_filter.pb.validate.h"
#include "test/extensions/filters/http/ext_proc/utils.h"
#include "test/integration/filters/common.h"
#include "test/integration/http_integration.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "ocpdiag/core/testing/status_matchers.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExternalProcessing {

using envoy::config::route::v3::Route;
using envoy::config::route::v3::VirtualHost;
using envoy::extensions::filters::http::ext_proc::v3::ExtProcPerRoute;
using envoy::extensions::filters::http::ext_proc::v3::ProcessingMode;
using envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager;
using Envoy::Extensions::HttpFilters::ExternalProcessing::verifyMultipleHeaderValues;
using Envoy::Protobuf::Any;
using Envoy::Protobuf::MapPair;
using envoy::service::ext_proc::v3::BodyResponse;
using envoy::service::ext_proc::v3::CommonResponse;
using envoy::service::ext_proc::v3::HeadersResponse;
using envoy::service::ext_proc::v3::HttpBody;
using envoy::service::ext_proc::v3::HttpHeaders;
using envoy::service::ext_proc::v3::HttpTrailers;
using envoy::service::ext_proc::v3::ImmediateResponse;
using envoy::service::ext_proc::v3::ProcessingRequest;
using envoy::service::ext_proc::v3::ProcessingResponse;
using envoy::service::ext_proc::v3::ProtocolConfiguration;
using envoy::service::ext_proc::v3::TrailersResponse;
using Extensions::HttpFilters::ExternalProcessing::DEFAULT_DEFERRED_CLOSE_TIMEOUT_MS;
using Extensions::HttpFilters::ExternalProcessing::HeaderProtosEqual;
using Extensions::HttpFilters::ExternalProcessing::makeHeaderValue;
using Extensions::HttpFilters::ExternalProcessing::OnProcessingResponseFactory;
using Extensions::HttpFilters::ExternalProcessing::TestOnProcessingResponseFactory;
using Http::LowerCaseString;
using test::integration::filters::LoggingTestFilterConfig;
using testing::_;
using testing::Not;

using namespace std::chrono_literals;

INSTANTIATE_TEST_SUITE_P(IpVersionsClientTypeDeferredProcessing, ExtProcIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS);

TEST_P(ExtProcIntegrationTest, ServerWaitForBodyBeforeSendsHeaderRespDuplexStreamed) {
  const std::string body_sent(64 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc server receives the body.
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);

  // The ext_proc server sends back the header response.
  serverSendHeaderResp();
  // The ext_proc server sends back the body response.
  uint32_t total_resp_body_msg = 2 * total_req_body_msg;
  const std::string body_upstream(total_resp_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  verifyDownstreamResponse(*response, 200);
}

// Regression test for https://github.com/envoyproxy/envoy/issues/46841
// A filter ahead of ext_proc moves the first request body frame into the
// filter-manager buffer via addDecodedData() and then returns Continue
// (the pattern a wasm filter follows when it resumes after buffering a chunk).
// The just-buffered frame must still be forwarded down the chain, so the
// ext_proc server in FULL_DUPLEX_STREAMED mode must observe the full
// request body byte-for-byte. Before the fix the first frame was dropped.
TEST_P(ExtProcIntegrationTest, AddDataAndContinueBeforeExtProcDuplexStreamed) {
  const std::string body_sent(64 * 1024, 's');

  auto* processing_mode = proto_config_.mutable_processing_mode();
  processing_mode->set_request_header_mode(ProcessingMode::SEND);
  processing_mode->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
  processing_mode->set_request_trailer_mode(ProcessingMode::SEND);
  processing_mode->set_response_header_mode(ProcessingMode::SKIP);

  // initializeConfig() prepends the ext_proc filter; prepending our filter
  // afterwards places it ahead of ext_proc in the decode chain, i.e.
  // [add-data-and-continue-filter, ext_proc].
  initializeConfig();
  config_helper_.prependFilter(R"EOF(
    name: add-data-and-continue-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.AddDataAndContinueFilterConfig
  )EOF");
  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl default_headers;
  HttpTestUtility::addDefaultHeaders(default_headers);
  auto encoder_decoder = codec_client_->startRequest(default_headers);
  request_encoder_ = &encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, body_sent, true);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc server must receive the entire request body, byte-for-byte.
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);
  EXPECT_GT(total_req_body_msg, 0);

  // Send responses back so the request completes cleanly.
  serverSendHeaderResp();
  uint32_t total_resp_body_msg = 2 * total_req_body_msg;
  const std::string body_upstream(total_resp_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_);

  handleUpstreamRequest();
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, LargeBodyTestDuplexStreamed) {
  const std::string body_sent(2 * 1024 * 1024, 's');
  initializeConfigDuplexStreamed(false);

  // Retain `FakeStream` instances until `processor_connection_` is disconnected so the
  // `FakeUpstream` HTTP/2 codec never holds a dangling `StreamCallbacks` or `RequestDecoder`
  // pointer to a freed `FakeStream`.
  std::vector<FakeStreamPtr> processor_streams;
  processor_streams.reserve(30);

  // Sends 30 consecutive requests, each carrying 2MB data.
  // The processor gRPC connection is established once on the first iteration and reused across all
  // iterations; each iteration opens a new gRPC stream on that persistent connection. This matches
  // real ext_proc behavior and avoids the per-iteration connection-churn race.
  for (int i = 0; i < 30; i++) {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    Http::TestRequestHeaderMapImpl default_headers;
    HttpTestUtility::addDefaultHeaders(default_headers);

    std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> encoder_decoder =
        codec_client_->startRequest(default_headers);
    request_encoder_ = &encoder_decoder.first;
    IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
    codec_client_->sendData(*request_encoder_, body_sent, true);

    // On the first iteration, wait for the gRPC connection to be established.
    if (i == 0) {
      EXPECT_TRUE(grpc_upstreams_[0]->waitForHttpConnection(*dispatcher_, processor_connection_));
    }
    // Each iteration opens a new gRPC stream on the persistent processor connection.
    ProcessingRequest header_request;
    EXPECT_TRUE(processor_connection_->waitForNewStream(*dispatcher_, processor_stream_));
    EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, header_request));
    EXPECT_TRUE(header_request.has_request_headers());

    // The ext_proc server receives the body.
    uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);
    EXPECT_GT(total_req_body_msg, 0);
    // The ext_proc server sends back the header response (startGrpcStream is per-stream).
    serverSendHeaderResp();
    // The ext_proc server sends back body responses, which include 50 chunks,
    // and each chunk contains 64KB data, thus totally ~3MB per request.
    uint32_t total_resp_body_msg = 50;
    const std::string body_response(64 * 1024, 'r');
    const std::string body_upstream(total_resp_body_msg * 64 * 1024, 'r');
    serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, /*end_of_stream*/ true,
                                     /*response*/ false, body_response);
    // Finish server side stream so that graceful close does not hang waiting for it.
    processor_stream_->finishGrpcStream(Grpc::Status::Ok);

    handleUpstreamRequest();
    EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
    EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
    verifyDownstreamResponse(*response, 200);

    // Clean up per-iteration upstream/downstream state; processor_connection_ stays alive.
    processor_streams.push_back(std::move(processor_stream_));
    cleanupUpstreamAndDownstream();
  }

  ASSERT_TRUE(processor_connection_->close());
  ASSERT_TRUE(processor_connection_->waitForDisconnect());
  processor_connection_.reset();
}

// Buffer the whole message including header, body and trailer before sending response.
TEST_P(ExtProcIntegrationTest,
       ServerWaitForBodyAndTrailerBeforeSendsHeaderRespDuplexStreamedSmallBody) {
  const std::string body_sent(128 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer-foo", "yes"}};
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);

  std::string body_received;
  bool end_stream = false;
  uint32_t total_req_body_msg = 0;
  while (!end_stream) {
    ProcessingRequest request;
    EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, request));
    EXPECT_TRUE(request.has_request_body() || request.has_request_trailers());
    if (!request.has_request_trailers()) {
      // request_body is received
      absl::StrAppend(&body_received, request.request_body().body());
      total_req_body_msg++;
    } else {
      // request_trailer is received.
      end_stream = true;
    }
  }
  EXPECT_TRUE(end_stream);
  EXPECT_EQ(body_received, body_sent);

  // The ext_proc server sends back the header response.
  serverSendHeaderResp();

  // The ext_proc server sends back the body response.
  uint32_t total_resp_body_msg = total_req_body_msg / 2;
  const std::string body_upstream(total_resp_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, false);

  // The ext_proc server sends back the trailer response.
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  verifyDownstreamResponse(*response, 200);
}

// The body is large. The server sends some body responses after buffering some amount of data.
// The server continuously does so until the entire body processing is done.
TEST_P(ExtProcIntegrationTest, ServerSendBodyRespWithouRecvEntireBodyDuplexStreamed) {
  const std::string body_sent(256 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer-foo", "yes"}};
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  Http::TestRequestHeaderMapImpl expected_request_headers{{":scheme", "http"},
                                                          {":method", "GET"},
                                                          {"host", "host"},
                                                          {":path", "/"},
                                                          {"x-forwarded-proto", "http"}};
  EXPECT_THAT(header_request.request_headers().headers(),
              HeaderProtosEqual(expected_request_headers));

  std::string body_received;
  bool end_stream = false;
  uint32_t total_req_body_msg = 0;
  bool header_resp_sent = false;
  std::string body_upstream;

  while (!end_stream) {
    ProcessingRequest request;
    EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, request));
    EXPECT_TRUE(request.has_request_body() || request.has_request_trailers());
    if (!request.has_request_trailers()) {
      // Buffer the entire body.
      absl::StrAppend(&body_received, request.request_body().body());
      total_req_body_msg++;
      // After receiving every 7 body chunks, the server sends back three body responses.
      if (total_req_body_msg % 7 == 0) {
        if (!header_resp_sent) {
          // Before sending the 1st body response, sends a header response.
          serverSendHeaderResp();
          header_resp_sent = true;
        }
        ProcessingResponse response_body;
        for (uint32_t i = 0; i < 3; i++) {
          body_upstream += std::to_string(i);
          auto* streamed_response = response_body.mutable_request_body()
                                        ->mutable_response()
                                        ->mutable_body_mutation()
                                        ->mutable_streamed_response();
          streamed_response->set_body(std::to_string(i));
          processor_stream_->sendGrpcMessage(response_body);
        }
      }
    } else {
      // request_trailer is received.
      end_stream = true;
      Http::TestResponseTrailerMapImpl expected_trailers{{"x-trailer-foo", "yes"}};
      EXPECT_THAT(request.request_trailers().trailers(), HeaderProtosEqual(expected_trailers));
    }
  }
  EXPECT_TRUE(end_stream);
  EXPECT_EQ(body_received, body_sent);

  // Send one more body response at the end.
  ProcessingResponse response_body;
  auto* streamed_response = response_body.mutable_request_body()
                                ->mutable_response()
                                ->mutable_body_mutation()
                                ->mutable_streamed_response();
  streamed_response->set_body("END");
  processor_stream_->sendGrpcMessage(response_body);
  body_upstream += "END";

  // The ext_proc server sends back the trailer response.
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, DuplexStreamedInBothDirection) {
  const std::string body_sent(8 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true, true);

  // The ext_proc server receives the headers/body.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);

  // The ext_proc server sends back the response.
  serverSendHeaderResp();
  uint32_t total_resp_body_msg = 2 * total_req_body_msg;
  const std::string body_upstream(total_resp_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  // The ext_proc server receives the responses from backend server.
  ProcessingRequest header_response;
  serverReceiveHeaderReq(header_response, false, true);
  uint32_t total_rsp_body_msg = serverReceiveBodyDuplexStreamed("", processor_stream_, true, false);

  // The ext_proc server sends back the response.
  serverSendHeaderResp(false, true);
  serverSendBodyRespDuplexStreamed(total_rsp_body_msg * 3, processor_stream_, true, true);

  verifyDownstreamResponse(*response, 200);
}

// With FULL_DUPLEX_STREAMED mode configured, failure_mode_allow can only be false.
// If the ext_proc server sends out-of-order response, it causes Envoy to send
// local reply to the client, and reset the HTTP stream.
TEST_P(ExtProcIntegrationTest, ServerSendOutOfOrderResponseDuplexStreamed) {
  const std::string body_sent(8 * 1024, 's');
  // Enable FULL_DUPLEX_STREAMED body processing in both directions.
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true, true);

  // The ext_proc server receives the request headers and body.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);
  // The ext_proc server sends back the body response, which is wrong.
  processor_stream_->startGrpcStream();
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_);
  // Envoy sends 500 response code to the client.
  verifyDownstreamResponse(*response, 500);
}

// The ext_proc server failed to send response in time trigger Envoy HCM stream_idle_timeout.
TEST_P(ExtProcIntegrationTest, ServerWaitTooLongBeforeSendRespDuplexStreamed) {
  // Set HCM stream_idle_timeout to be 10s. Note one can also set the
  // RouteAction:idle_timeout under the route configuration to override it.
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void { hcm.mutable_stream_idle_timeout()->set_seconds(10); });

  const std::string body_sent(8 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);

  // The ext_proc server receives the headers and body.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);

  // The ext_proc server waits for 12s before sending any response.
  // HCM stream_idle_timeout is triggered, and local reply is sent to downstream.
  timeSystem().advanceTimeWaitImpl(std::chrono::milliseconds(12000));
  verifyDownstreamResponse(*response, 504);
}

// Testing the case that when the client does not send trailers, if the ext_proc server sends
// back a synthesized trailer, it is ignored by Envoy and never reaches the upstream server.
// Without the end_of_stream indication, this test fails. Disable it for now.
TEST_P(ExtProcIntegrationTest, DISABLED_DuplexStreamedServerResponseWithSynthesizedTrailer) {
  const std::string body_sent(64 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc server receives the body.
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);

  // The ext_proc server sends back the header response.
  serverSendHeaderResp();
  // The ext_proc server sends back the body response.
  uint32_t total_resp_body_msg = 2 * total_req_body_msg;
  const std::string body_upstream(total_resp_body_msg, 'r');
  // The end_of_stream of the last body response is false.
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, false, false);
  // The ext_proc server sends back a synthesized trailer response.
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  EXPECT_EQ(upstream_request_->trailers(), nullptr);
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, ModeOverrideNoneToFullDuplex) {
  proto_config_.mutable_processing_mode()->set_response_header_mode(ProcessingMode::SKIP);
  proto_config_.set_allow_mode_override(true);
  initializeConfig();
  HttpIntegrationTest::initialize();

  std::string body_str = std::string(10, 'a');
  std::string upstream_body_str = std::string(5, 'b');
  auto response = sendDownstreamRequestWithBody(body_str, std::nullopt);
  // Process request header message.
  processGenericMessage(
      *grpc_upstreams_[0], true, [](const ProcessingRequest&, ProcessingResponse& resp) {
        resp.mutable_request_headers();
        resp.mutable_mode_override()->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
        return true;
      });

  processRequestBodyMessage(
      *grpc_upstreams_[0], false,
      [&body_str, &upstream_body_str](const HttpBody& body, BodyResponse& resp) {
        EXPECT_TRUE(body.end_of_stream());
        EXPECT_EQ(body.body(), body_str);
        auto* streamed_response =
            resp.mutable_response()->mutable_body_mutation()->mutable_streamed_response();
        streamed_response->set_body(upstream_body_str);
        streamed_response->set_end_of_stream(true);
        return true;
      });
  handleUpstreamRequest();
  EXPECT_EQ(upstream_request_->body().toString(), upstream_body_str);
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, NoneToFullDuplexMoreDataAfterModeOverride) {
  proto_config_.mutable_processing_mode()->set_response_header_mode(ProcessingMode::SKIP);
  proto_config_.set_allow_mode_override(true);
  initializeConfig();
  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  codec_client_->sendData(*request_encoder_, 10, false);
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  // Process request header message.
  processGenericMessage(
      *grpc_upstreams_[0], true, [](const ProcessingRequest&, ProcessingResponse& resp) {
        resp.mutable_request_headers();
        resp.mutable_mode_override()->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
        return true;
      });

  processRequestBodyMessage(
      *grpc_upstreams_[0], false, [](const HttpBody& body, BodyResponse& resp) {
        EXPECT_FALSE(body.end_of_stream());
        EXPECT_EQ(body.body().size(), 10);
        auto* streamed_response =
            resp.mutable_response()->mutable_body_mutation()->mutable_streamed_response();
        streamed_response->set_body("bbbbb");
        streamed_response->set_end_of_stream(false);
        return true;
      });

  codec_client_->sendData(*request_encoder_, 20, true);

  processRequestBodyMessage(
      *grpc_upstreams_[0], false, [](const HttpBody& body, BodyResponse& resp) {
        EXPECT_TRUE(body.end_of_stream());
        EXPECT_EQ(body.body().size(), 20);
        auto* streamed_response =
            resp.mutable_response()->mutable_body_mutation()->mutable_streamed_response();
        streamed_response->set_body("0123456789");
        streamed_response->set_end_of_stream(true);
        return true;
      });

  handleUpstreamRequest();
  EXPECT_EQ(upstream_request_->body().toString(), "bbbbb0123456789");
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, ServerWaitforEnvoyHalfCloseThenCloseStream) {
  scoped_runtime_.mergeValues({{"envoy.reloadable_features.ext_proc_graceful_grpc_close", "true"}});
  proto_config_.mutable_processing_mode()->set_request_body_mode(
      ProcessingMode::FULL_DUPLEX_STREAMED);
  proto_config_.mutable_processing_mode()->set_request_trailer_mode(ProcessingMode::SEND);
  proto_config_.mutable_processing_mode()->set_response_header_mode(ProcessingMode::SKIP);
  initializeConfig();
  HttpIntegrationTest::initialize();
  auto response = sendDownstreamRequestWithBody("foo", std::nullopt);

  processRequestHeadersMessage(*grpc_upstreams_[0], true,
                               [](const HttpHeaders& headers, HeadersResponse&) {
                                 EXPECT_FALSE(headers.end_of_stream());
                                 return true;
                               });
  processRequestBodyMessage(
      *grpc_upstreams_[0], false, [](const HttpBody& body, BodyResponse& resp) {
        EXPECT_TRUE(body.end_of_stream());
        EXPECT_EQ(body.body().size(), 3);
        auto* streamed_response =
            resp.mutable_response()->mutable_body_mutation()->mutable_streamed_response();
        streamed_response->set_body("bar");
        streamed_response->set_end_of_stream(true);
        return true;
      });

  // Server closes the stream.
  processor_stream_->finishGrpcStream(Grpc::Status::Ok);

  handleUpstreamRequest();
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersInRequestProcessing) {
  two_ext_proc_filters_ = true;
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap&) {
    // Filter-1
    proto_config_1_.mutable_processing_mode()->Clear();
    auto* processing_mode_1 = proto_config_1_.mutable_processing_mode();
    processing_mode_1->set_request_header_mode(ProcessingMode::SEND);
    processing_mode_1->set_response_header_mode(ProcessingMode::SKIP);
    addDownstreamExtProcFilter("ext_proc_server_1", grpc_upstreams_[1], proto_config_1_,
                               "envoy.filters.http.ext_proc_1");
    // Filter-0
    proto_config_.mutable_processing_mode()->Clear();
    auto* processing_mode = proto_config_.mutable_processing_mode();
    processing_mode->set_request_header_mode(ProcessingMode::SEND);
    processing_mode->set_response_header_mode(ProcessingMode::SKIP);
    processing_mode->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
    processing_mode->set_request_trailer_mode(ProcessingMode::SEND);
    addDownstreamExtProcFilter("ext_proc_server_0", grpc_upstreams_[0], proto_config_,
                               "envoy.filters.http.ext_proc");
  });

  const std::string body_sent(3 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc_server_0 receives the body.
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);
  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp();
  // The ext_proc_server_0 sends back a few chunks of the body responses.
  const std::string body_upstream(total_req_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg - 1, processor_stream_, /*end_stream*/ false,
                                   false, "");

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);
  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp();

  timeSystem().advanceTimeWaitImpl(20ms);
  // The ext_proc_server_0 now sends back the last chunk of the body responses.
  serverSendBodyRespDuplexStreamed(1, processor_stream_, /*end_stream*/ true, false, "");

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);
  verifyDownstreamResponse(*response, 200);
}

TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersInResponseProcessing) {
  two_ext_proc_filters_ = true;
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap&) {
    // Filter-0
    proto_config_.mutable_processing_mode()->Clear();
    auto* processing_mode = proto_config_.mutable_processing_mode();
    processing_mode->set_response_header_mode(ProcessingMode::SEND);
    processing_mode->set_request_header_mode(ProcessingMode::SKIP);
    processing_mode->set_response_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
    processing_mode->set_response_trailer_mode(ProcessingMode::SEND);
    addDownstreamExtProcFilter("ext_proc_server_0", grpc_upstreams_[0], proto_config_,
                               "envoy.filters.http.ext_proc");
    // Filter-1
    proto_config_1_.mutable_processing_mode()->Clear();
    auto* processing_mode_1 = proto_config_1_.mutable_processing_mode();
    processing_mode_1->set_response_header_mode(ProcessingMode::SEND);
    processing_mode_1->set_request_header_mode(ProcessingMode::SKIP);
    addDownstreamExtProcFilter("ext_proc_server_1", grpc_upstreams_[1], proto_config_1_,
                               "envoy.filters.http.ext_proc_1");
  });

  const std::string body_sent(3 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);
  handleUpstreamRequest();

  // The ext_proc_server_0 receives the responses from the backend server.
  ProcessingRequest header_response;
  serverReceiveHeaderReq(header_response, true, true);
  (void)serverReceiveBodyDuplexStreamed("", processor_stream_, true, false);
  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp(true, true);
  // The ext_proc_server_0 sends back a few chunks of the body responses.
  uint32_t total_resp_body_msg = 5;
  const std::string body_downstream(total_resp_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg - 1, processor_stream_, /*end_stream*/ false,
                                   /*response*/ true, "");

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_response, true, true);
  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp(true, true);

  timeSystem().advanceTimeWaitImpl(20ms);
  // The ext_proc_server_0 now sends back the last chunk of the body responses.
  serverSendBodyRespDuplexStreamed(1, processor_stream_, /*end_stream*/ true, /*response*/ true,
                                   "");
  verifyDownstreamResponse(*response, 200);
  EXPECT_EQ(body_downstream, response->body());
}

// without trailers, server fully buffers the message before sending back the response.
TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersBothDuplexInBothDirection) {
  twoExtProcFiltersFullDuplexConfig();

  const std::string body_sent(5 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc_server_0 receives the body.
  uint32_t total_req_body_msg = serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);
  // The ext_proc_server_0 sends back the response.
  serverSendHeaderResp();
  const std::string body_upstream(total_req_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, /*end_stream*/ true,
                                   false, "");

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);
  uint32_t total_req_body_msg_1 =
      serverReceiveBodyDuplexStreamed(body_upstream, processor_stream_1_, false, true);
  EXPECT_EQ(total_req_body_msg_1, total_req_body_msg);
  // The ext_proc_server_1 sends back the response.
  server1SendHeaderResp();
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_1_, /*end_stream*/ true,
                                   false, "");

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header_1", "new_1"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  // Now the response processing. In this direction, filter-1 sees the message first.
  ProcessingRequest header_response;
  server1ReceiveHeaderReq(header_response, false, true);
  (void)serverReceiveBodyDuplexStreamed("", processor_stream_1_, true, false);
  server1SendHeaderResp(false, true);
  uint32_t total_resp_body_msg = 5;
  const std::string body_server_1(total_resp_body_msg, 'm');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_1_, /*end_stream*/ true,
                                   /*response*/ true, "m");

  // Now the ext_proc_server_0 receives the message.
  serverReceiveHeaderReq(header_response, false, true);
  (void)serverReceiveBodyDuplexStreamed(body_server_1, processor_stream_, true, true);
  serverSendHeaderResp(false, true);
  total_resp_body_msg = 7;
  const std::string body_downstream(total_resp_body_msg, 'n');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, /*end_stream*/ true,
                                   /*response*/ true, "n");

  verifyDownstreamResponse(*response, 200);
  EXPECT_EQ(body_downstream, response->body());
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header_1", "new_1"));
}

// Without trailers,  server buffers one chunks of body before sending back the response.
TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersBothDuplexInBothDirectionNoTrailerRandom) {
  twoExtProcFiltersFullDuplexConfig();

  const std::string body_sent(10 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, true, false);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);

  // The ext_proc_server_0 receives one body chunk.
  ProcessingRequest body_request;
  EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_request_body());

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp();
  // The ext_proc_server_0 sends back one body chunk.
  ProcessingResponse response_body;
  BodyResponse* body_resp;
  body_resp = response_body.mutable_request_body();
  auto* body_mut = body_resp->mutable_response()->mutable_body_mutation();
  auto* streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("r");
  processor_stream_->sendGrpcMessage(response_body);

  // The ext_proc_server_0 receives the reset of the body chunks.
  uint32_t total_req_body_msg =
      serverReceiveBodyDuplexStreamed("", processor_stream_, false, false);

  // The ext_proc_server_0 sends back the body responses.
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, /*end_stream*/ true,
                                   false, "");

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);

  // The ext_proc_server_1 receives one body chunk.
  EXPECT_TRUE(processor_stream_1_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_request_body());

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp();

  // The ext_proc_server_1 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_request_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("r");
  processor_stream_1_->sendGrpcMessage(response_body);

  // The ext_proc_server_1 receives the rest of the body chunks.
  total_req_body_msg = serverReceiveBodyDuplexStreamed("", processor_stream_1_, false, false);

  // The ext_proc_server_1 sends back the body responses.
  const std::string body_upstream(total_req_body_msg + 1, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_1_, /*end_stream*/ true,
                                   false, "");

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  for (int i = 0; i < 10; ++i) {
    upstream_request_->encodeData(1024, i < 9 ? false : true);
  }

  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header_1", "new_1"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  ASSERT_EQ(upstream_request_->trailers(), nullptr);

  // Now the response processing. In this direction, filter-1 sees the message first.
  ProcessingRequest header_response;
  server1ReceiveHeaderReq(header_response, false, true);
  // The ext_proc_server_1 receives one body chunk.
  EXPECT_TRUE(processor_stream_1_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_response_body());

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp(false, true);
  // The ext_proc_server_1 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_response_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("n");
  processor_stream_1_->sendGrpcMessage(response_body);

  (void)serverReceiveBodyDuplexStreamed("", processor_stream_1_, true, false);

  uint32_t total_resp_body_msg = 10;
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_1_, /*end_stream*/ true,
                                   /*response*/ true, "m");

  // Now the ext_proc_server_0 receives the message.
  serverReceiveHeaderReq(header_response, false, true);

  // The ext_proc_server_0 receives one body chunk.
  EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_response_body());

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp(false, true);
  // The ext_proc_server_0 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_response_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("n");
  processor_stream_->sendGrpcMessage(response_body);

  (void)serverReceiveBodyDuplexStreamed("", processor_stream_, true, false);
  total_resp_body_msg = 10;
  const std::string body_downstream(total_resp_body_msg + 1, 'n');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, /*end_stream*/ true,
                                   /*response*/ true, "n");

  verifyDownstreamResponse(*response, 200);
  EXPECT_EQ(body_downstream, response->body());
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header_1", "new_1"));
}

TEST_P(ExtProcIntegrationTest, KeepContentLengthDuplexStreamed) {
  const std::string body_sent(10, 'a');
  proto_config_.set_allow_content_length_header(true);
  initializeConfigDuplexStreamed(false);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("POST");
  headers.setContentLength(body_sent.size());

  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, body_sent, true);

  // The ext_proc server receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc server receives the body.
  serverReceiveBodyDuplexStreamed(body_sent, processor_stream_);

  // The ext_proc server sends back the header response with updated content-length.
  processor_stream_->startGrpcStream();
  ProcessingResponse response_header;
  auto* header_resp = response_header.mutable_request_headers();
  auto* header_mutation = header_resp->mutable_response()->mutable_header_mutation();
  auto* cl_header = header_mutation->add_set_headers();
  cl_header->mutable_header()->set_key("content-length");
  cl_header->mutable_header()->set_raw_value("100");
  processor_stream_->sendGrpcMessage(response_header);

  // The ext_proc server sends back the body response with 100 'a's.
  const std::string new_body(100, 'a');
  serverSendBodyRespDuplexStreamed(1, processor_stream_, /*end_stream*/ true,
                                   /*response*/ false, new_body);

  handleUpstreamRequest();

  // Verify that the content length header is updated to 100.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("content-length", "100"));
  EXPECT_EQ(upstream_request_->body().toString(), new_body);

  verifyDownstreamResponse(*response, 200);
}

// With trailers, request direction, fully buffered
TEST_P(ExtProcIntegrationTest,
       TwoExtProcFiltersBothDuplexInRequestDirectionWithTrailerFullyBuffered) {
  two_ext_proc_filters_ = true;
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap&) {
    // Filter-1
    proto_config_1_.mutable_processing_mode()->Clear();
    auto* processing_mode_1 = proto_config_1_.mutable_processing_mode();
    processing_mode_1->set_request_header_mode(ProcessingMode::SEND);
    processing_mode_1->set_response_header_mode(ProcessingMode::SKIP);
    processing_mode_1->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
    processing_mode_1->set_request_trailer_mode(ProcessingMode::SEND);
    addDownstreamExtProcFilter("ext_proc_server_1", grpc_upstreams_[1], proto_config_1_,
                               "envoy.filters.http.ext_proc_1");
    // Filter-0
    proto_config_.mutable_processing_mode()->Clear();
    auto* processing_mode = proto_config_.mutable_processing_mode();
    processing_mode->set_request_header_mode(ProcessingMode::SEND);
    processing_mode->set_response_header_mode(ProcessingMode::SKIP);
    processing_mode->set_request_body_mode(ProcessingMode::FULL_DUPLEX_STREAMED);
    processing_mode->set_request_trailer_mode(ProcessingMode::SEND);
    addDownstreamExtProcFilter("ext_proc_server_0", grpc_upstreams_[0], proto_config_,
                               "envoy.filters.http.ext_proc");
  });

  const std::string body_sent(10 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, false, false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer-foo", "yes"}};
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc_server_0 receives the body and trailers.
  uint32_t total_req_body_msg =
      serverReceiveBodyDuplexStreamed("", processor_stream_, false, false);

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp();

  // The ext_proc_server_0 sends back the body and trailers.
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);

  // The ext_proc_server_1 receives the body and trailers.
  total_req_body_msg = serverReceiveBodyDuplexStreamed("", processor_stream_1_, false, false);

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp();

  // The ext_proc_server_1 sends back the body and trailers.
  const std::string body_upstream(total_req_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_1_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_1_, false);

  handleUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header_1", "new_1"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  ASSERT_NE(upstream_request_->trailers(), nullptr);
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer", "new"));
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer_1", "new_1"));

  verifyDownstreamResponse(*response, 200);
}

// With trailers, both directions, server fully buffers.
TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersBothDuplexInBothDirectionWithTrailerFullyBuffered) {
  twoExtProcFiltersFullDuplexConfig();

  const std::string body_sent(10 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, false, false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer-foo", "yes"}};
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);
  // The ext_proc_server_0 receives the body and trailers.
  uint32_t total_req_body_msg =
      serverReceiveBodyDuplexStreamed("", processor_stream_, false, false);

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp();

  // The ext_proc_server_0 sends back the body and trailers.
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);

  // The ext_proc_server_1 receives the body and trailers.
  total_req_body_msg = serverReceiveBodyDuplexStreamed("", processor_stream_1_, false, false);

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp();

  // The ext_proc_server_1 sends back the body and trailers.
  const std::string body_upstream(total_req_body_msg, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_1_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_1_, false);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  for (int i = 0; i < 10; ++i) {
    upstream_request_->encodeData(1024, false);
  }
  upstream_request_->encodeTrailers(Http::TestResponseTrailerMapImpl{{"x-test-trailers", "Yes"}});

  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header_1", "new_1"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  ASSERT_NE(upstream_request_->trailers(), nullptr);
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer", "new"));
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer_1", "new_1"));

  // Now the response processing. In this direction, filter-1 sees the message first.
  ProcessingRequest header_response;
  server1ReceiveHeaderReq(header_response, false, true);
  (void)serverReceiveBodyDuplexStreamed("", processor_stream_1_, true, false);
  server1SendHeaderResp(false, true);
  uint32_t total_resp_body_msg = 10;
  const std::string body_server_1(total_resp_body_msg, 'm');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_1_, /*end_stream*/ false,
                                   /*response*/ true, "m");
  serverSendTrailerRespDuplexStreamed(processor_stream_1_, true);

  // Now the ext_proc_server_0 receives the message.
  serverReceiveHeaderReq(header_response, false, true);
  (void)serverReceiveBodyDuplexStreamed(body_server_1, processor_stream_, true, false);
  serverSendHeaderResp(false, true);
  total_resp_body_msg = 10;
  const std::string body_downstream(total_resp_body_msg, 'n');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, /*end_stream*/ false,
                                   /*response*/ true, "n");
  serverSendTrailerRespDuplexStreamed(processor_stream_, true);

  verifyDownstreamResponse(*response, 200);
  EXPECT_EQ(body_downstream, response->body());
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header_1", "new_1"));
}

// With trailers, both directions, server buffers one chunks of body before sending back the
// response.
TEST_P(ExtProcIntegrationTest, TwoExtProcFiltersBothDuplexInBothDirectionWithTrailerRandom) {
  twoExtProcFiltersFullDuplexConfig();

  const std::string body_sent(10 * 1024, 's');
  IntegrationStreamDecoderPtr response = initAndSendDataDuplexStreamedMode(body_sent, false, false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer-foo", "yes"}};
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // The ext_proc_server_0 receives the headers.
  ProcessingRequest header_request;
  serverReceiveHeaderReq(header_request);

  // The ext_proc_server_0 receives one body chunk.
  ProcessingRequest body_request;
  EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_request_body());

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp();
  // The ext_proc_server_0 sends back one body chunk.
  ProcessingResponse response_body;
  BodyResponse* body_resp;
  body_resp = response_body.mutable_request_body();
  auto* body_mut = body_resp->mutable_response()->mutable_body_mutation();
  auto* streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("r");
  processor_stream_->sendGrpcMessage(response_body);

  // The ext_proc_server_0 receives the body and trailers.
  uint32_t total_req_body_msg =
      serverReceiveBodyDuplexStreamed("", processor_stream_, false, false);

  // The ext_proc_server_0 sends back the body and trailers.
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_, false);

  // The ext_proc_server_1 receives the headers.
  server1ReceiveHeaderReq(header_request);

  // The ext_proc_server_1 receives one body chunk.
  EXPECT_TRUE(processor_stream_1_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_request_body());

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp();
  // The ext_proc_server_1 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_request_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("r");
  processor_stream_1_->sendGrpcMessage(response_body);

  // The ext_proc_server_1 receives the body and trailers.
  total_req_body_msg = serverReceiveBodyDuplexStreamed("", processor_stream_1_, false, false);

  // The ext_proc_server_1 sends back the body and trailers.
  const std::string body_upstream(total_req_body_msg + 1, 'r');
  serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_1_, /*end_stream*/ false,
                                   false, "");
  serverSendTrailerRespDuplexStreamed(processor_stream_1_, false);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  for (int i = 0; i < 10; ++i) {
    upstream_request_->encodeData(1024, false);
  }
  upstream_request_->encodeTrailers(Http::TestResponseTrailerMapImpl{{"x-test-trailers", "Yes"}});

  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-new-header_1", "new_1"));
  EXPECT_EQ(upstream_request_->body().toString(), body_upstream);

  ASSERT_NE(upstream_request_->trailers(), nullptr);
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer", "new"));
  EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-new-trailer_1", "new_1"));

  // Now the response processing. In this direction, filter-1 sees the message first.
  ProcessingRequest header_response;
  server1ReceiveHeaderReq(header_response, false, true);
  // The ext_proc_server_1 receives one body chunk.
  EXPECT_TRUE(processor_stream_1_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_response_body());

  // The ext_proc_server_1 sends back the header response.
  server1SendHeaderResp(false, true);
  // The ext_proc_server_1 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_response_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("n");
  processor_stream_1_->sendGrpcMessage(response_body);

  (void)serverReceiveBodyDuplexStreamed("", processor_stream_1_, true, false);

  uint32_t total_resp_body_msg = 10;
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_1_, /*end_stream*/ false,
                                   /*response*/ true, "m");
  serverSendTrailerRespDuplexStreamed(processor_stream_1_, true);

  // Now the ext_proc_server_0 receives the message.
  serverReceiveHeaderReq(header_response, false, true);

  // The ext_proc_server_0 receives one body chunk.
  EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, body_request));
  EXPECT_TRUE(body_request.has_response_body());

  // The ext_proc_server_0 sends back the header response.
  serverSendHeaderResp(false, true);
  // The ext_proc_server_0 sends back one body chunk.
  response_body.Clear();
  body_resp = response_body.mutable_response_body();
  body_mut = body_resp->mutable_response()->mutable_body_mutation();
  streamed_response = body_mut->mutable_streamed_response();
  streamed_response->set_body("n");
  processor_stream_->sendGrpcMessage(response_body);

  (void)serverReceiveBodyDuplexStreamed("", processor_stream_, true, false);
  total_resp_body_msg = 10;
  const std::string body_downstream(total_resp_body_msg + 1, 'n');
  serverSendBodyRespDuplexStreamed(total_resp_body_msg, processor_stream_, /*end_stream*/ false,
                                   /*response*/ true, "n");
  serverSendTrailerRespDuplexStreamed(processor_stream_, true);

  verifyDownstreamResponse(*response, 200);
  EXPECT_EQ(body_downstream, response->body());
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header", "new"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-new-header_1", "new_1"));
}

TEST_P(ExtProcIntegrationTest, ModeOverrideEmptyBodyBeforeHeadersResponse) {
  // Set default mode to STREAMED for request body.
  proto_config_.mutable_processing_mode()->set_request_body_mode(ProcessingMode::STREAMED);
  proto_config_.mutable_processing_mode()->set_response_header_mode(ProcessingMode::SKIP);
  initializeConfig();
  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);

  // Start request, headers only, end_stream = false
  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);

  // Send empty data with end_stream = true
  codec_client_->sendData(*request_encoder_, 0, true);

  // Process request header message.
  // The server responds normally (no mode override).
  processGenericMessage(*grpc_upstreams_[0], true,
                        [](const ProcessingRequest&, ProcessingResponse& resp) {
                          resp.mutable_request_headers();
                          return true;
                        });

  // The server should receive the empty body chunk.
  processRequestBodyMessage(*grpc_upstreams_[0], false,
                            [](const HttpBody& body, BodyResponse& resp) {
                              EXPECT_TRUE(body.end_of_stream());
                              EXPECT_TRUE(body.body().empty());
                              resp.mutable_response();
                              return true;
                            });

  handleUpstreamRequest();
  verifyDownstreamResponse(*response, 200);
}

// Downstream push back sidestream and upstream with FULL_DUPLEX_STREAMED in both directions.
TEST_P(ExtProcIntegrationTest, DownstreamPushbackSidestreamAndUpstreamFullDuplex) {
  if (!IsEnvoyGrpc()) {
    GTEST_SKIP() << "Ext_Proc flow control only applies to Envoy gRPC";
  }
  initializeDownstreamPushbackConfig(ProcessingMode::FULL_DUPLEX_STREAMED, /*send_headers=*/true,
                                     /*send_trailers=*/true);

  envoy::config::core::v3::Http2ProtocolOptions http2_options =
      ::Envoy::Http2::Utility::initializeAndValidateOptions(
          envoy::config::core::v3::Http2ProtocolOptions())
          .value();
  http2_options.mutable_initial_stream_window_size()->set_value(65535);
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), http2_options);
  Http::TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");
  auto encoder_decoder = codec_client_->startRequest(request_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, "hello world", true);

  ProcessingRequest req_body;
  EXPECT_TRUE(grpc_upstreams_[0]->waitForHttpConnection(*dispatcher_, processor_connection_));
  EXPECT_TRUE(processor_connection_->waitForNewStream(*dispatcher_, processor_stream_));
  ASSERT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, req_body));
  ASSERT_TRUE(req_body.has_request_body());
  EXPECT_TRUE(req_body.request_body().end_of_stream());
  processor_stream_->startGrpcStream();
  serverSendBodyRespDuplexStreamed(/*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/true, /*response=*/false, "hello world");
  waitForNextUpstreamRequest();

  // Disable downstream reading so data backs up in the downstream HTTP/2 stream buffer.
  codec_client_->connection()->readDisable(true);

  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-upstream-header", "test-value"}},
      false);
  constexpr size_t kLargeDataSize = 128 * 1024;
  const std::string response_body(kLargeDataSize, 'x');
  upstream_request_->encodeData(response_body, /*end_stream=*/false);

  processResponseHeadersMessage(*grpc_upstreams_[0], /*first_message=*/false, std::nullopt);

  ProcessingRequest body_request;
  ASSERT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, body_request));
  ASSERT_TRUE(body_request.has_response_body());

  // Exceed the 65535-byte HTTP/2 initial stream window plus 1024-byte buffer limit so the
  // downstream stream stays above high watermark while downstream reads are disabled.
  const std::string mutated_body(kLargeDataSize, 'a');
  serverSendBodyRespDuplexStreamed(/*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/true, mutated_body);

  verifyUpstreamAndSidestreamFlowControlPaused(/*expect_sidestream_paused=*/true);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  const size_t body_size_while_paused = response->body().size();

  // Send additional BodyResponse chunks while downstream reads remain disabled, run the
  // dispatcher, and verify the side-stream stays paused (paused > resumed) and the downstream
  // body does not grow until readDisable(false).
  constexpr uint32_t kExtraMutatedChunks = 2;
  serverSendBodyRespDuplexStreamed(kExtraMutatedChunks, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/true, mutated_body);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  const uint64_t paused_while_blocked =
      test_server_->counter("cluster.ext_proc_server_0.upstream_flow_control_paused_reading_total")
          ->value();
  const uint64_t resumed_while_blocked =
      test_server_->counter("cluster.ext_proc_server_0.upstream_flow_control_resumed_reading_total")
          ->value();
  EXPECT_GT(paused_while_blocked, resumed_while_blocked);
  EXPECT_EQ(response->body().size(), body_size_while_paused);

  codec_client_->connection()->readDisable(false);
  upstream_request_->encodeTrailers(Http::TestResponseTrailerMapImpl{{"x-test-trailers", "Yes"}});
  const uint32_t remaining_resp_body_msg = serverReceiveBodyDuplexStreamed(
      response_body.substr(body_request.response_body().body().size()), processor_stream_,
      /*response=*/true, /*compare_body=*/true);
  serverSendBodyRespDuplexStreamed(remaining_resp_body_msg, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/true);
  serverSendTrailerRespDuplexStreamed(processor_stream_, /*response=*/true);

  verifyDownstreamResponse(*response, 200);
  const uint64_t sidestream_paused =
      test_server_->counter("cluster.ext_proc_server_0.upstream_flow_control_paused_reading_total")
          ->value();
  EXPECT_GE(sidestream_paused, 1);
  test_server_->waitForCounter(
      "cluster.ext_proc_server_0.upstream_flow_control_resumed_reading_total",
      testing::Eq(sidestream_paused));
  EXPECT_THAT(response->headers(), ContainsHeader("x-upstream-header", "test-value"));
  EXPECT_EQ(response->body(),
            absl::StrCat(std::string((1 + kExtraMutatedChunks) * kLargeDataSize, 'a'),
                         std::string(remaining_resp_body_msg, 'r')));
  ASSERT_TRUE(response->trailers());
  EXPECT_THAT(*(response->trailers()), ContainsHeader("x-test-trailers", "Yes"));
  EXPECT_THAT(*(response->trailers()), ContainsHeader("x-new-trailer", "new"));
  cleanupUpstreamAndDownstream();
}

// Verify that when the client does not read the response until finishing its upload in
// FULL_DUPLEX_STREAMED mode, downstream high watermark does not pause the ext_proc side-stream
// while request processing is still in progress (avoiding deadlock), and immediately pauses the
// side-stream once request processing finishes.
TEST_P(ExtProcIntegrationTest, DownstreamPushbackDeferredUntilRequestCompleteFullDuplex) {
  if (!IsEnvoyGrpc()) {
    GTEST_SKIP() << "Ext_Proc flow control only applies to Envoy gRPC";
  }
  initializeDownstreamPushbackConfig(ProcessingMode::FULL_DUPLEX_STREAMED, /*send_headers=*/true,
                                     /*send_trailers=*/true);

  envoy::config::core::v3::Http2ProtocolOptions http2_options =
      ::Envoy::Http2::Utility::initializeAndValidateOptions(
          envoy::config::core::v3::Http2ProtocolOptions())
          .value();
  http2_options.mutable_initial_stream_window_size()->set_value(65535);
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), http2_options);
  Http::TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");
  auto encoder_decoder = codec_client_->startRequest(request_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  // Simulate a client that only starts reading the response after finishing sending the request.
  codec_client_->connection()->readDisable(true);

  // Send the first request body chunk (end_stream = false) and forward it to upstream.
  codec_client_->sendData(*request_encoder_, "chunk1", false);
  ProcessingRequest req_body_1;
  EXPECT_TRUE(grpc_upstreams_[0]->waitForHttpConnection(*dispatcher_, processor_connection_));
  EXPECT_TRUE(processor_connection_->waitForNewStream(*dispatcher_, processor_stream_));
  ASSERT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, req_body_1));
  ASSERT_TRUE(req_body_1.has_request_body());
  EXPECT_FALSE(req_body_1.request_body().end_of_stream());
  processor_stream_->startGrpcStream();
  serverSendBodyRespDuplexStreamed(/*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/false, "chunk1");

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 6));

  // Upstream sends headers and an initial response body chunk before the request upload finishes.
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-upstream-header", "test-value"}},
      false);
  upstream_request_->encodeData("early_resp", /*end_stream=*/false);

  processResponseHeadersMessage(*grpc_upstreams_[0], /*first_message=*/false, std::nullopt);
  ProcessingRequest resp_body_req;
  ASSERT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, resp_body_req));
  ASSERT_TRUE(resp_body_req.has_response_body());
  EXPECT_FALSE(resp_body_req.response_body().end_of_stream());

  // Exceed the 65535-byte HTTP/2 initial stream window plus the 1024-byte stream buffer limit so
  // the downstream stream remains above high watermark while downstream reads are disabled.
  constexpr size_t kLargeDataSize = 128 * 1024;
  const std::string mutated_body(kLargeDataSize, 'a');
  serverSendBodyRespDuplexStreamed(/*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/true, mutated_body);

  // Downstream write buffer is now above high watermark, which pauses the upstream connection,
  // but the ext_proc side-stream must NOT be paused yet because request decoding is still active.
  verifyUpstreamAndSidestreamFlowControlPaused(/*expect_sidestream_paused=*/false);

  // Send the final request chunk (end_stream = true). Once Envoy receives end_stream on the
  // request, the existing downstream high watermark immediately pauses the ext_proc side-stream
  // without waiting for ext_proc's reply to the final request chunk.
  codec_client_->sendData(*request_encoder_, "chunk2", true);
  ProcessingRequest req_body_2;
  ASSERT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, req_body_2));
  ASSERT_TRUE(req_body_2.has_request_body());
  EXPECT_TRUE(req_body_2.request_body().end_of_stream());
  verifyUpstreamAndSidestreamFlowControlPaused(/*expect_sidestream_paused=*/true);

  // Client starts reading after finishing sending the request; everything drains cleanly.
  codec_client_->connection()->readDisable(false);
  serverSendBodyRespDuplexStreamed(/*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/true, /*response=*/false, "chunk2");
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeData("tail", /*end_stream=*/true);
  const uint32_t remaining_resp_body_msg = serverReceiveBodyDuplexStreamed(
      "tail", processor_stream_, /*response=*/true, /*compare_body=*/true);
  serverSendBodyRespDuplexStreamed(remaining_resp_body_msg, processor_stream_,
                                   /*end_of_stream=*/true, /*response=*/true);

  verifyDownstreamResponse(*response, 200);
  EXPECT_THAT(response->headers(), ContainsHeader("x-upstream-header", "test-value"));
  EXPECT_EQ(response->body(),
            absl::StrCat(mutated_body, std::string(remaining_resp_body_msg, 'r')));
  cleanupUpstreamAndDownstream();
}

// Verify graceful gRPC close unwinds downstream high watermarks so a paused side-stream
// resumes reading and finishes cleanly on server close after the filter is destroyed.
TEST_P(ExtProcIntegrationTest, DownstreamPushbackGracefulCloseUnwindsSidestreamFullDuplex) {
  if (!IsEnvoyGrpc()) {
    GTEST_SKIP() << "Ext_Proc flow control only applies to Envoy gRPC";
  }
  scoped_runtime_.mergeValues({{"envoy.reloadable_features.ext_proc_graceful_grpc_close", "true"}});
  initializeDownstreamPushbackConfig(ProcessingMode::FULL_DUPLEX_STREAMED, /*send_headers=*/true,
                                     /*send_trailers=*/true);

  envoy::config::core::v3::Http2ProtocolOptions http2_options =
      ::Envoy::Http2::Utility::initializeAndValidateOptions(
          envoy::config::core::v3::Http2ProtocolOptions())
          .value();
  http2_options.mutable_initial_stream_window_size()->set_value(65535);
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), http2_options);
  Http::TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");
  auto encoder_decoder = codec_client_->startRequest(request_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, "hello world", true);

  processRequestBodyMessage(*grpc_upstreams_[0], /*first_message=*/true,
                            [&](const HttpBody& body, BodyResponse&) {
                              EXPECT_TRUE(body.end_of_stream());
                              serverSendBodyRespDuplexStreamed(
                                  /*total_resp_body_msg=*/1, processor_stream_,
                                  /*end_of_stream=*/true, /*response=*/false, "hello world");
                              return false;
                            });
  waitForNextUpstreamRequest();

  codec_client_->connection()->readDisable(true);

  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-upstream-header", "test-value"}},
      false);
  upstream_request_->encodeData("upstream_body", /*end_stream=*/false);

  processResponseHeadersMessage(*grpc_upstreams_[0], /*first_message=*/false, std::nullopt);
  const std::string mutated_body(128 * 1024, 'a');
  processResponseBodyMessage(*grpc_upstreams_[0], /*first_message=*/false,
                             [&](const HttpBody& body, BodyResponse&) {
                               EXPECT_FALSE(body.end_of_stream());
                               serverSendBodyRespDuplexStreamed(
                                   /*total_resp_body_msg=*/1, processor_stream_,
                                   /*end_of_stream=*/false, /*response=*/true, mutated_body);
                               return false;
                             });

  verifyUpstreamAndSidestreamFlowControlPaused(/*expect_sidestream_paused=*/true);

  // Reset downstream while paused; graceful close must unwind watermarks so side-stream resumes.
  codec_client_->sendReset(*request_encoder_);
  ASSERT_TRUE(processor_stream_->waitForEndStream(*dispatcher_));
  const uint64_t sidestream_paused =
      test_server_->counter("cluster.ext_proc_server_0.upstream_flow_control_paused_reading_total")
          ->value();
  EXPECT_GE(sidestream_paused, 1);
  test_server_->waitForCounter(
      "cluster.ext_proc_server_0.upstream_flow_control_resumed_reading_total",
      testing::Eq(sidestream_paused));

  processor_stream_->finishGrpcStream(Grpc::Status::Ok);
  test_server_->waitForGauge("cluster.ext_proc_server_0.upstream_rq_active", testing::Eq(0));

  codec_client_->connection()->readDisable(false);
  cleanupUpstreamAndDownstream();
}

class ExtProcDuplexRouterRetryIntegrationTest : public ExtProcIntegrationTest {
protected:
  // Returns the body the ext_proc server sends back.
  std::string sendBodyAndTrailersWithRouterRetry() {
    // With retries enabled the router keeps the body it sends upstream.
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* retry_policy = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route()
                                   ->mutable_retry_policy();
          retry_policy->set_retry_on("5xx");
          retry_policy->mutable_num_retries()->set_value(1);
        });
    const std::string body_sent(8 * 1024, 's');
    response_ = initAndSendDataDuplexStreamedMode(body_sent, false);
    Http::TestRequestTrailerMapImpl request_trailers{{"x-trailer-foo", "yes"}};
    codec_client_->sendTrailers(*request_encoder_, request_trailers);

    ProcessingRequest header_request;
    serverReceiveHeaderReq(header_request);
    uint32_t total_req_body_msg = 0;
    bool trailers_received = false;
    while (!trailers_received) {
      ProcessingRequest request;
      EXPECT_TRUE(processor_stream_->waitForGrpcMessage(*dispatcher_, request));
      trailers_received = request.has_request_trailers();
      total_req_body_msg += request.has_request_body() ? 1 : 0;
    }

    // The body is injected to the router first, then the trailers response resumes ext_proc.
    serverSendHeaderResp();
    serverSendBodyRespDuplexStreamed(total_req_body_msg, processor_stream_, false);
    serverSendTrailerRespDuplexStreamed(processor_stream_, false);

    handleUpstreamRequest();
    verifyDownstreamResponse(*response_, 200);
    return std::string(total_req_body_msg, 'r');
  }

  IntegrationStreamDecoderPtr response_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientTypeDeferredProcessing,
                         ExtProcDuplexRouterRetryIntegrationTest, GRPC_CLIENT_INTEGRATION_PARAMS);

// https://github.com/envoyproxy/envoy/issues/45470
TEST_P(ExtProcDuplexRouterRetryIntegrationTest, BodyNotDuplicatedWithPerFilterBuffer) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "true"}});
  const std::string body_upstream = sendBodyAndTrailersWithRouterRetry();
  EXPECT_EQ(body_upstream, upstream_request_->body().toString());
}

TEST_P(ExtProcDuplexRouterRetryIntegrationTest, BodyDuplicatedWithoutPerFilterBuffer) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "false"}});
  const std::string body_upstream = sendBodyAndTrailersWithRouterRetry();
  // Legacy behavior: resuming ext_proc replays the body kept by the router.
  EXPECT_EQ(body_upstream + body_upstream, upstream_request_->body().toString());
}

} // namespace ExternalProcessing
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
