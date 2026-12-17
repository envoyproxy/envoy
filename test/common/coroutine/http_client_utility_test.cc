#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/http_client.h"
#include "source/common/coroutine/http_client_utility.h"
#include "source/common/coroutine/launch.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/message_impl.h"

#include "test/common/coroutine/http_client_test_common.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Coroutine {
namespace Http {
namespace {

using ::Envoy::StatusHelpers::HasStatusCode;
using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

using HttpClientUtilityTest = HttpClientCoroutineTest;
using HttpClientUtilityAsyncClientImplTest = HttpClientAsyncClientImplTest;

using ResponseResult = absl::StatusOr<Envoy::Http::ResponseMessagePtr>;

std::unique_ptr<Envoy::Http::RequestMessageImpl> makeRequestMessage(absl::string_view path,
                                                                    absl::string_view body = "") {
  auto message = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders(path));
  if (!body.empty()) {
    message->body().add(body);
  }
  return message;
}

void addRequestTrailer(Envoy::Http::RequestMessage& message, absl::string_view key,
                       absl::string_view value) {
  auto trailers = Envoy::Http::RequestTrailerMapImpl::create();
  trailers->addCopy(Envoy::Http::LowerCaseString(key), value);
  message.trailers(std::move(trailers));
}

// ---------------------------------------------------------------------------
// getFullResponse() tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientUtilityTest, GetFullResponseAcceptsBodyAtExactLimit) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  std::optional<ResponseResult> result;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader), /*max_body_size=*/10), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("12345", /*end_stream=*/false);
  holder->deliverData("67890", /*end_stream=*/false);
  EXPECT_FALSE(result.has_value());
  holder->deliverTrailers("x-resp-t", "val");
  holder->deliverComplete();

  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("200", result->value()->headers().getStatusValue());
  EXPECT_EQ("1234567890", result->value()->bodyAsString());
  ASSERT_NE(result->value()->trailers(), nullptr);
  EXPECT_EQ("val", result->value()
                       ->trailers()
                       ->get(Envoy::Http::LowerCaseString("x-resp-t"))[0]
                       ->value()
                       .getStringView());
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseOverflowResetsStreamBeforeOnDone) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));
  bool reset_called = false;
  EXPECT_CALL(*holder->stream, reset()).WillOnce(Invoke([&]() {
    reset_called = true;
    holder->deliverReset();
  }));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  std::optional<ResponseResult> result;
  bool done_saw_reset = false;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader), /*max_body_size=*/8), executor_,
      [&](ResponseResult r) {
        result = std::move(r);
        done_saw_reset = reset_called;
      },
      StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("12345", /*end_stream=*/false);
  EXPECT_FALSE(result.has_value());

  // The second chunk exceeds the limit. The reader resets the stream from inside onData(), before
  // the task reports its result.
  holder->deliverData("6789", /*end_stream=*/false);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
  EXPECT_TRUE(done_saw_reset);
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseOverflowOnFinalChunkNeedsNoReset) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));
  // No reset() expectation: the response is already complete when the final chunk overflows.

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  std::optional<ResponseResult> result;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader), /*max_body_size=*/0), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("a", /*end_stream=*/true);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
  holder->deliverComplete();
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseChecksChunksQueuedBeforeStart) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));
  expectResetOnStream(*holder);

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("already-too-big", /*end_stream=*/false);

  std::optional<ResponseResult> result;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader), /*max_body_size=*/5), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseReturnsAbortedOnResetWhileBufferingBody) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  std::optional<ResponseResult> result;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader)), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("partial", /*end_stream=*/false);
  EXPECT_FALSE(result.has_value());

  holder->deliverReset();
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseUnawaitedTaskResetsStream) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));
  expectResetOnStream(*holder);

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
  {
    auto task = getFullResponse(std::move(stream_or->reader));
    (void)task;
  } // Task destroyed unawaited -> resets stream.
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, GetFullResponseCancelledResetsStreamBeforeOnDone) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));
  bool reset_called = false;
  EXPECT_CALL(*holder->stream, reset()).WillOnce(Invoke([&]() {
    reset_called = true;
    holder->deliverReset();
  }));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  bool done_saw_reset = false;
  auto h = launch(
      getFullResponse(std::move(stream_or->reader)), executor_,
      [&](ResponseResult r) {
        EXPECT_THAT(r, HasStatusCode(absl::StatusCode::kCancelled));
        done_saw_reset = reset_called;
      },
      StartMode::Inline);
  h.cancel();
  EXPECT_TRUE(done_saw_reset);
  holder->destroyStream();
}

// ---------------------------------------------------------------------------
// request() tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientUtilityTest, RequestRejectsNullMessage) {
  // No start() expectation: a null request never reaches the client.
  std::optional<ResponseResult> result;
  auto h = launch(
      request(async_client_, nullptr, Envoy::Http::AsyncClient::StreamOptions()), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kInvalidArgument));
}

TEST_F(HttpClientUtilityTest, RequestPreCancelledBeforeStartDoesNotStartStream) {
  // No start() expectation on the strict mock: a pre-cancelled request must bail out before
  // starting a stream or sending headers.
  std::optional<ResponseResult> result;
  auto h = launch(
      request(async_client_, makeRequestMessage("/pre-cancelled", "body"),
              Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Scheduled);
  h.cancel();
  executor_->drain();
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
}

TEST_F(HttpClientUtilityTest, RequestStartsLazilyAndSendsHeaderOnlyRequest) {
  // Creating the task does not call start().
  auto task = request(async_client_, makeRequestMessage("/lazy"),
                      Envoy::Http::AsyncClient::StreamOptions());

  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true))
      .WillOnce(Invoke([](Envoy::Http::RequestHeaderMap& headers, bool) {
        EXPECT_EQ("/lazy", headers.getPathValue());
        EXPECT_EQ("POST", headers.getMethodValue());
      }));

  std::optional<ResponseResult> result;
  auto h = launch(
      std::move(task), executor_, [&](ResponseResult r) { result = std::move(r); },
      StartMode::Scheduled);
  EXPECT_EQ(holder->callbacks, nullptr);
  executor_->drain();
  ASSERT_NE(holder->callbacks, nullptr);

  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("200", result->value()->headers().getStatusValue());

  // request() holds no StreamInfoHandle, so destroying the stream must not touch streamInfo().
  testing::Mock::VerifyAndClearExpectations(holder->stream.get());
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, RequestSendsBodyAndTrailers) {
  auto holder = expectStartStream();
  std::string sent_body;
  EXPECT_CALL(*holder->stream, sendHeaders(_, false))
      .WillOnce(Invoke([](Envoy::Http::RequestHeaderMap& headers, bool) {
        EXPECT_EQ("/full", headers.getPathValue());
      }));
  EXPECT_CALL(*holder->stream, sendData(_, false))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_body = data.toString();
        data.drain(data.length());
      }));
  EXPECT_CALL(*holder->stream, sendTrailers(_))
      .WillOnce(Invoke([](Envoy::Http::RequestTrailerMap& trailers) {
        EXPECT_EQ("sig",
                  trailers.get(Envoy::Http::LowerCaseString("x-sig"))[0]->value().getStringView());
      }));

  auto message = makeRequestMessage("/full", "payload");
  addRequestTrailer(*message, "x-sig", "sig");

  std::optional<ResponseResult> result;
  auto h = launch(
      request(async_client_, std::move(message), Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  EXPECT_EQ("payload", sent_body);
  EXPECT_FALSE(result.has_value());

  holder->deliverHeaders("201", /*end_stream=*/false);
  holder->deliverData("created", /*end_stream=*/true);
  holder->deliverComplete();

  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("201", result->value()->headers().getStatusValue());
  EXPECT_EQ("created", result->value()->bodyAsString());
  EXPECT_EQ(result->value()->trailers(), nullptr);
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, RequestSendsBodyOnly) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendData(_, true)).WillOnce(Invoke([](Buffer::Instance& data, bool) {
    EXPECT_EQ("body-only", data.toString());
    data.drain(data.length());
  }));

  std::optional<ResponseResult> result;
  auto h = launch(
      request(async_client_, makeRequestMessage("/post", "body-only"),
              Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, RequestSendsTrailersOnly) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendTrailers(_))
      .WillOnce(Invoke([](Envoy::Http::RequestTrailerMap& trailers) {
        EXPECT_EQ("1",
                  trailers.get(Envoy::Http::LowerCaseString("x-end"))[0]->value().getStringView());
      }));

  auto message = makeRequestMessage("/trailers");
  addRequestTrailer(*message, "x-end", "1");

  std::optional<ResponseResult> result;
  auto h = launch(
      request(async_client_, std::move(message), Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientUtilityTest, RequestReturnsInlineLocalReplyWithoutSendingBody) {
  // 1. Body only: the local reply completes the stream inside sendHeaders(), so sendData() must
  //    not run.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) {
          holder->deliverHeaders("503", /*end_stream=*/false);
          holder->deliverData("local-503", /*end_stream=*/true);
          holder->deliverComplete();
        }));

    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/post", "skipped-body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ("503", result->value()->headers().getStatusValue());
    EXPECT_EQ("local-503", result->value()->bodyAsString());
    holder->destroyStream();
  }

  // 2. Body and trailers: neither sendData() nor sendTrailers() runs.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) {
          holder->deliverHeaders("503", /*end_stream=*/true);
          holder->deliverComplete();
        }));

    auto message = makeRequestMessage("/post", "skipped-body");
    addRequestTrailer(*message, "x-end", "1");

    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, std::move(message), Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ("503", result->value()->headers().getStatusValue());
    holder->destroyStream();
  }
}

TEST_F(HttpClientUtilityTest, RequestPropagatesStartFailureAndResets) {
  // 1. start() failure returns InvalidArgumentError.
  {
    EXPECT_CALL(async_client_, start(_, _)).WillOnce(Return(nullptr));
    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/fail-start"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kInvalidArgument));
  }

  // 2. Reset inside sendHeaders() of a header-only request returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->deliverReset(); }));
    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/inline-reset"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 3. Reset inside sendHeaders() of a request with a body returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->deliverReset(); }));
    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/inline-reset", "body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 4. Reset inside sendData() returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, true)).WillOnce(Invoke([&](Buffer::Instance&, bool) {
      holder->deliverReset();
    }));
    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/body-reset", "body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientUtilityTest, RequestBodyWaitsForWriteBackpressure) {
  // 1. The body waits while the write buffer is above its high watermark, then goes out.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(
            Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->aboveHighWatermark(); }));
    bool body_sent = false;
    EXPECT_CALL(*holder->stream, sendData(_, true))
        .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
          body_sent = true;
          data.drain(data.length());
        }));

    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/slow", "body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    EXPECT_FALSE(body_sent);

    holder->belowLowWatermark();
    executor_->drain();
    EXPECT_TRUE(body_sent);
    EXPECT_FALSE(result.has_value());

    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    EXPECT_OK(*result);
    holder->destroyStream();
  }

  // 2. Cancelling during the wait resets the stream and returns CancelledError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(
            Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->aboveHighWatermark(); }));
    expectResetOnStream(*holder);

    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/slow", "body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
    EXPECT_FALSE(result.has_value());

    h.cancel();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
    holder->destroyStream();
  }

  // 3. An early response during the wait is returned, and the body is never sent.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(
            Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->aboveHighWatermark(); }));

    std::optional<ResponseResult> result;
    auto h = launch(
        request(async_client_, makeRequestMessage("/slow", "body"),
                Envoy::Http::AsyncClient::StreamOptions()),
        executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

    holder->deliverHeaders("413", /*end_stream=*/true);
    holder->deliverComplete();
    EXPECT_FALSE(result.has_value());
    executor_->drain();
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ("413", result->value()->headers().getStatusValue());
    holder->destroyStream();
  }
}

// ---------------------------------------------------------------------------
// Real Http::AsyncClientImpl tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientUtilityAsyncClientImplTest, GetFullResponseOverflowResetsRealStream) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, true));

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/overflow")));

  std::optional<ResponseResult> result;
  auto reader_handle = launch(
      getFullResponse(std::move(stream_or->reader), /*max_body_size=*/10), executor_,
      [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/false);

  // The reader resets the real AsyncStreamImpl from inside its onData() callback.
  EXPECT_CALL(upstreamStream(), resetStream(Envoy::Http::StreamResetReason::LocalReset));
  Buffer::OwnedImpl too_big(std::string(20, 'x'));
  response_decoder_->decodeData(too_big, /*end_stream=*/false);

  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientUtilityAsyncClientImplTest, RequestRoundTripOnRealStream) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, true));

  std::optional<ResponseResult> result;
  auto h = launch(
      request(*client_, makeRequestMessage("/echo", "ping"),
              Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);
  EXPECT_FALSE(result.has_value());

  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/false);
  Buffer::OwnedImpl body("pong");
  response_decoder_->decodeData(body, /*end_stream=*/true);

  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("200", result->value()->headers().getStatusValue());
  EXPECT_EQ("pong", result->value()->bodyAsString());
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientUtilityAsyncClientImplTest, RequestReturnsRouterLocalReplyOnRealStream) {
  // No healthy upstream: the router sends a 503 local reply from inside sendHeaders(). request()
  // must skip the body and return that reply.
  ON_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillByDefault([] {
    return Upstream::HostSelectionResponse{nullptr};
  });
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  std::optional<ResponseResult> result;
  auto h = launch(
      request(*client_, makeRequestMessage("/no-host", "body"),
              Envoy::Http::AsyncClient::StreamOptions()),
      executor_, [&](ResponseResult r) { result = std::move(r); }, StartMode::Inline);

  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("503", result->value()->headers().getStatusValue());
  dispatcher_.clearDeferredDeleteList();
}

} // namespace
} // namespace Http
} // namespace Coroutine
} // namespace Envoy
