// Changing the default behavior of ext_proc is generally not allowed. While you may add tests, you
// generally should not change or remove existing tests.

#include "envoy/extensions/filters/http/ext_proc/v3/ext_proc.pb.h"

#include "source/common/http/http_service_headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/http/ext_proc/http_client/http_client_impl.h"

#include "test/mocks/server/server_factory_context.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExternalProcessing {
namespace {

using envoy::service::ext_proc::v3::ProcessingRequest;
using envoy::service::ext_proc::v3::ProcessingResponse;
using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;
using ::testing::ReturnRef;

class ExtProcHttpClientTest : public testing::Test {
public:
  ~ExtProcHttpClientTest() override = default;

  const std::string default_http_config_ = R"EOF(
  http_service:
    http_service:
      http_uri:
        uri: "ext_proc_server_0:9000"
        cluster: "ext_proc_server_0"
        timeout:
          seconds: 500
  processing_mode:
    request_header_mode: "SEND"
    response_header_mode: "SKIP"
  )EOF";

  void SetUp() override {
    TestUtility::loadFromYaml(default_http_config_, config_);
    auto headers_applicator = Http::HttpServiceHeadersApplicator::createOrThrow(
        config_.http_service().http_service(), context_);
    client_ = std::make_unique<ExtProcHttpClient>(config_, context_, std::move(headers_applicator));
  }

protected:
  envoy::extensions::filters::http::ext_proc::v3::ExternalProcessor config_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Upstream::MockClusterManager& cm_{context_.cluster_manager_};
  std::unique_ptr<ExtProcHttpClient> client_;
  testing::NiceMock<Http::MockAsyncClientRequest> async_request_{
      &cm_.thread_local_cluster_.async_client_};
};

TEST_F(ExtProcHttpClientTest, Basic) {
  SetUp();

  client_->cancel();
  client_->context();
  Tracing::MockSpan parent_span;
  client_->onBeforeFinalizeUpstreamSpan(parent_span, nullptr);
  Http::AsyncClient::FailureReason reason = Envoy::Http::AsyncClient::FailureReason::Reset;
  client_->onFailure(async_request_, reason);
  reason = Envoy::Http::AsyncClient::FailureReason::ExceedResponseBufferLimit;
  client_->onFailure(async_request_, reason);
}

TEST_F(ExtProcHttpClientTest, JsonDecodingErrorTest) {
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({
      {":status", "200"},
  }));
  Http::ResponseMessagePtr response_ok_with_bad_body(
      new Http::ResponseMessageImpl(std::move(resp_headers)));
  response_ok_with_bad_body->body().add("foo-bar");
  client_->onSuccess(async_request_, std::move(response_ok_with_bad_body));
}

TEST_F(ExtProcHttpClientTest, EmptyResponseBodyTest) {
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({
      {":status", "200"},
  }));
  Http::ResponseMessagePtr response_ok_with_empty_body(
      new Http::ResponseMessageImpl(std::move(resp_headers)));
  client_->onSuccess(async_request_, std::move(response_ok_with_empty_body));
}

TEST_F(ExtProcHttpClientTest, ResponseStatusNotOkTest) {
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({
      {":status", "403"},
  }));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  client_->onSuccess(async_request_, std::move(response));
}

TEST_F(ExtProcHttpClientTest, WrongResponseStatusTest) {
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({
      {":status", "foo"},
  }));
  Http::ResponseMessagePtr response_foo(new Http::ResponseMessageImpl(std::move(resp_headers)));
  client_->onSuccess(async_request_, std::move(response_foo));
}

class MockRequestCallbacks
    : public Envoy::Extensions::Common::ExternalProcessing::RequestCallbacks<ProcessingResponse> {
public:
  MOCK_METHOD(void, onComplete, (ProcessingResponse & response), (override));
  MOCK_METHOD(void, onError, (), (override));
};

// Builds a side stream server reply with the given status and the ProcessingResponse as JSON body.
Http::ResponseMessagePtr makeHttpResponse(const std::string& status,
                                          const ProcessingResponse& processing_response) {
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl({{":status", status}}))));
  response->body().add(MessageUtil::getJsonStringFromMessageOrError(processing_response));
  return response;
}

ProcessingResponse requestHeadersResponse() {
  ProcessingResponse response;
  response.mutable_request_headers();
  return response;
}

ProcessingResponse responseHeadersResponse() {
  ProcessingResponse response;
  response.mutable_response_headers();
  return response;
}

void setStreamInfo(Http::MockAsyncClientOngoingRequest& request,
                   StreamInfo::StreamInfo& stream_info) {
  ON_CALL(request, streamInfo()).WillByDefault(ReturnRef(stream_info));
  ON_CALL(testing::Const(request), streamInfo()).WillByDefault(ReturnRef(stream_info));
}

// The ext_proc filter can send its next message from inside RequestCallbacks::onComplete(). For
// example, when the request headers response resumes decoding and the route answers locally, the
// local reply is encoded on the same call stack and the filter sends the response headers message.
// The client must keep tracking that new request, so that cancel() (called by the filter when the
// downstream stream is destroyed) cancels it. The request that has just completed must not be
// cancelled, and getStreamInfo() returns its stream info until the new request is sent.
TEST_F(ExtProcHttpClientTest, ReentrantSendRequestFromOnCompleteIsTrackedAndCancelled) {
  cm_.initializeThreadLocalClusters({"ext_proc_server_0"});
  auto& async_client = cm_.thread_local_cluster_.async_client_;
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> first_request(&async_client);
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> second_request(&async_client);
  StreamInfo::StreamInfoImpl first_stream_info{context_.timeSource(), nullptr,
                                               StreamInfo::FilterState::LifeSpan::FilterChain};
  StreamInfo::StreamInfoImpl second_stream_info{context_.timeSource(), nullptr,
                                                StreamInfo::FilterState::LifeSpan::FilterChain};
  setStreamInfo(first_request, first_stream_info);
  setStreamInfo(second_request, second_stream_info);
  EXPECT_CALL(async_client, startRequest_(_, _, _))
      .WillOnce(Return(&first_request))
      .WillOnce(Return(&second_request));
  EXPECT_CALL(first_request, cancel()).Times(0);

  testing::StrictMock<MockRequestCallbacks> callbacks;
  EXPECT_CALL(callbacks, onComplete(_)).WillOnce(Invoke([&](ProcessingResponse& response) {
    EXPECT_TRUE(response.has_request_headers());
    EXPECT_EQ(&first_stream_info, client_->getStreamInfo());
    client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
    EXPECT_EQ(&second_stream_info, client_->getStreamInfo());
  }));

  client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  EXPECT_EQ(&first_stream_info, client_->getStreamInfo());
  client_->onSuccess(first_request, makeHttpResponse("200", requestHeadersResponse()));
  EXPECT_EQ(&second_stream_info, client_->getStreamInfo());

  EXPECT_CALL(second_request, cancel());
  client_->cancel();
  EXPECT_EQ(nullptr, client_->getStreamInfo());
}

// Same for RequestCallbacks::onError(): a request sent from inside the error callback must be
// tracked, and cancelled when the client is destroyed, and the failed request must not be
// cancelled.
TEST_F(ExtProcHttpClientTest, ReentrantSendRequestFromOnErrorIsTrackedAndCancelled) {
  cm_.initializeThreadLocalClusters({"ext_proc_server_0"});
  auto& async_client = cm_.thread_local_cluster_.async_client_;
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> first_request(&async_client);
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> second_request(&async_client);
  StreamInfo::StreamInfoImpl first_stream_info{context_.timeSource(), nullptr,
                                               StreamInfo::FilterState::LifeSpan::FilterChain};
  setStreamInfo(first_request, first_stream_info);
  EXPECT_CALL(async_client, startRequest_(_, _, _))
      .WillOnce(Return(&first_request))
      .WillOnce(Return(&second_request));
  EXPECT_CALL(first_request, cancel()).Times(0);

  testing::StrictMock<MockRequestCallbacks> callbacks;
  EXPECT_CALL(callbacks, onError()).WillOnce(Invoke([&]() {
    EXPECT_EQ(&first_stream_info, client_->getStreamInfo());
    client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  }));

  client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  client_->onSuccess(first_request, makeHttpResponse("500", requestHeadersResponse()));

  EXPECT_CALL(second_request, cancel());
  client_.reset();
}

// The same when the request fails with a reset: the async client has already finalized the failed
// request, so the next request sent from inside RequestCallbacks::onError() must not cancel it.
TEST_F(ExtProcHttpClientTest, ReentrantSendRequestFromOnFailureDoesNotCancelFailedRequest) {
  cm_.initializeThreadLocalClusters({"ext_proc_server_0"});
  auto& async_client = cm_.thread_local_cluster_.async_client_;
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> first_request(&async_client);
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> second_request(&async_client);
  StreamInfo::StreamInfoImpl first_stream_info{context_.timeSource(), nullptr,
                                               StreamInfo::FilterState::LifeSpan::FilterChain};
  StreamInfo::StreamInfoImpl second_stream_info{context_.timeSource(), nullptr,
                                                StreamInfo::FilterState::LifeSpan::FilterChain};
  setStreamInfo(first_request, first_stream_info);
  setStreamInfo(second_request, second_stream_info);
  EXPECT_CALL(async_client, startRequest_(_, _, _))
      .WillOnce(Return(&first_request))
      .WillOnce(Return(&second_request));
  EXPECT_CALL(first_request, cancel()).Times(0);

  testing::StrictMock<MockRequestCallbacks> callbacks;
  EXPECT_CALL(callbacks, onError()).WillOnce(Invoke([&]() {
    EXPECT_EQ(&first_stream_info, client_->getStreamInfo());
    client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  }));

  client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  client_->onFailure(first_request, Http::AsyncClient::FailureReason::Reset);
  EXPECT_EQ(&second_stream_info, client_->getStreamInfo());

  EXPECT_CALL(second_request, cancel());
  client_.reset();
}

// A cancel() from inside the callback, for example when the filter closes the stream to the side
// service while it handles the reply, must not cancel the request that has just completed.
// getStreamInfo() returns its stream info for the duration of the callback only.
TEST_F(ExtProcHttpClientTest, CancelFromOnCompleteDoesNotCancelCompletedRequest) {
  cm_.initializeThreadLocalClusters({"ext_proc_server_0"});
  auto& async_client = cm_.thread_local_cluster_.async_client_;
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> request(&async_client);
  StreamInfo::StreamInfoImpl stream_info{context_.timeSource(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  setStreamInfo(request, stream_info);
  EXPECT_CALL(async_client, startRequest_(_, _, _)).WillOnce(Return(&request));
  EXPECT_CALL(request, cancel()).Times(0);

  testing::StrictMock<MockRequestCallbacks> callbacks;
  EXPECT_CALL(callbacks, onComplete(_)).WillOnce(Invoke([&](ProcessingResponse&) {
    client_->cancel();
    EXPECT_EQ(&stream_info, client_->getStreamInfo());
  }));

  client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  client_->onSuccess(request, makeHttpResponse("200", requestHeadersResponse()));
  EXPECT_EQ(nullptr, client_->getStreamInfo());
  client_.reset();
}

// The reply to a request sent from inside RequestCallbacks::onComplete() must be delivered to the
// callbacks of that request.
TEST_F(ExtProcHttpClientTest, ReentrantSendRequestFromOnCompleteDeliversSecondResponse) {
  cm_.initializeThreadLocalClusters({"ext_proc_server_0"});
  auto& async_client = cm_.thread_local_cluster_.async_client_;
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> first_request(&async_client);
  testing::NiceMock<Http::MockAsyncClientOngoingRequest> second_request(&async_client);
  EXPECT_CALL(async_client, startRequest_(_, _, _))
      .WillOnce(Return(&first_request))
      .WillOnce(Return(&second_request));
  EXPECT_CALL(first_request, cancel()).Times(0);
  EXPECT_CALL(second_request, cancel()).Times(0);

  testing::StrictMock<MockRequestCallbacks> callbacks;
  EXPECT_CALL(callbacks, onComplete(_))
      .WillOnce(Invoke([&](ProcessingResponse& response) {
        EXPECT_TRUE(response.has_request_headers());
        client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
      }))
      .WillOnce(Invoke(
          [](ProcessingResponse& response) { EXPECT_TRUE(response.has_response_headers()); }));

  client_->sendRequest(ProcessingRequest(), false, 1, &callbacks, nullptr);
  client_->onSuccess(first_request, makeHttpResponse("200", requestHeadersResponse()));
  client_->onSuccess(second_request, makeHttpResponse("200", responseHeadersResponse()));
}

} // namespace
} // namespace ExternalProcessing
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
