#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/http_client.h"
#include "source/common/coroutine/launch.h"
#include "source/common/coroutine/status_macros.h"
#include "source/common/coroutine/task.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/http/context_impl.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/message_impl.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/router.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "test/common/coroutine/manual_executor.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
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
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::StrictMock;

Envoy::Http::RequestHeaderMapPtr makeRequestHeaders(absl::string_view path = "/test") {
  auto headers = Envoy::Http::RequestHeaderMapImpl::create();
  headers->setMethod("POST");
  headers->setPath(path);
  headers->setHost("example.com");
  headers->setScheme("http");
  return headers;
}

Envoy::Http::ResponseHeaderMapPtr makeResponseHeaders(absl::string_view status = "200") {
  auto headers = Envoy::Http::ResponseHeaderMapImpl::create();
  headers->setStatus(status);
  return headers;
}

Buffer::InstancePtr makeBuffer(absl::string_view data) {
  return std::make_unique<Buffer::OwnedImpl>(data);
}

// Bundles a MockAsyncClientStream with a real StreamInfoImpl and captured callbacks so tests can
// drive callbacks and simulate deferredDelete at any exact point.
struct MockStreamHolder {
  explicit MockStreamHolder(Event::SimulatedTimeSystem& time_system)
      : stream_info(Envoy::Http::Protocol::Http2, time_system, nullptr,
                    StreamInfo::FilterState::LifeSpan::FilterChain),
        stream(std::make_unique<StrictMock<Envoy::Http::MockAsyncClientStream>>()) {
    ON_CALL(*stream, streamInfo()).WillByDefault(ReturnRef(stream_info));
    ON_CALL(std::as_const(*stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  }

  StreamInfo::StreamInfoImpl stream_info;
  std::unique_ptr<StrictMock<Envoy::Http::MockAsyncClientStream>> stream;
  Envoy::Http::AsyncClient::StreamCallbacks* callbacks{nullptr};
  Envoy::Http::SidestreamWatermarkCallbacks* watermark_callbacks{nullptr};
  uint32_t high_watermark_count{0};

  void aboveHighWatermark() {
    ASSERT_NE(watermark_callbacks, nullptr);
    ++high_watermark_count;
    watermark_callbacks->onSidestreamAboveHighWatermark();
  }

  void belowLowWatermark() {
    ASSERT_NE(watermark_callbacks, nullptr);
    ASSERT_GT(high_watermark_count, 0U);
    --high_watermark_count;
    watermark_callbacks->onSidestreamBelowLowWatermark();
  }

  // Matches `UpstreamRequest::cleanUp()` draining outstanding high-watermark calls before
  // delivering `onReset()` or final response frames.
  void drainWatermarks() {
    while (high_watermark_count > 0) {
      belowLowWatermark();
    }
  }

  void deliverHeaders(absl::string_view status, bool end_stream) {
    ASSERT_NE(callbacks, nullptr);
    if (end_stream) {
      drainWatermarks();
    }
    callbacks->onHeaders(makeResponseHeaders(status), end_stream);
  }

  void deliverData(absl::string_view data, bool end_stream) {
    ASSERT_NE(callbacks, nullptr);
    if (end_stream) {
      drainWatermarks();
    }
    Buffer::OwnedImpl buf(data);
    callbacks->onData(buf, end_stream);
  }

  void deliverTrailers(absl::string_view key, absl::string_view value) {
    ASSERT_NE(callbacks, nullptr);
    drainWatermarks();
    auto trailers = Envoy::Http::ResponseTrailerMapImpl::create();
    trailers->addCopy(Envoy::Http::LowerCaseString(key), value);
    callbacks->onTrailers(std::move(trailers));
  }

  void deliverComplete() {
    ASSERT_NE(callbacks, nullptr);
    callbacks->onComplete();
  }

  void deliverReset() {
    ASSERT_NE(callbacks, nullptr);
    drainWatermarks();
    callbacks->onReset();
  }

  void destroyStream() {
    stream.reset();
    callbacks = nullptr;
    watermark_callbacks = nullptr;
  }
};

class HttpClientCoroutineTest : public testing::Test {
public:
  HttpClientCoroutineTest() : executor_(std::make_shared<ManualExecutor>()) {
    EXPECT_CALL(async_client_, dispatcher()).Times(testing::AnyNumber());
  }

  std::unique_ptr<MockStreamHolder> expectStartStream(bool allow_stream_info = true) {
    auto holder = std::make_unique<MockStreamHolder>(time_system_);
    MockStreamHolder* raw = holder.get();
    EXPECT_CALL(async_client_, start(_, _))
        .WillOnce(Invoke([raw](Envoy::Http::AsyncClient::StreamCallbacks& cb,
                               const Envoy::Http::AsyncClient::StreamOptions&) {
          raw->callbacks = &cb;
          return raw->stream.get();
        }))
        .RetiresOnSaturation();
    EXPECT_CALL(*raw->stream, setWatermarkCallbacks(_))
        .WillOnce(Invoke([raw](Envoy::Http::SidestreamWatermarkCallbacks& cb) {
          raw->watermark_callbacks = &cb;
        }));
    if (allow_stream_info) {
      EXPECT_CALL(*raw->stream, streamInfo()).Times(testing::AnyNumber());
      EXPECT_CALL(std::as_const(*raw->stream), streamInfo()).Times(testing::AnyNumber());
    }
    return holder;
  }

  void expectResetOnStream(MockStreamHolder& holder) {
    EXPECT_CALL(*holder.stream, reset()).WillOnce(Invoke([&holder]() { holder.deliverReset(); }));
  }

  Event::SimulatedTimeSystem time_system_;
  std::shared_ptr<ManualExecutor> executor_;
  StrictMock<Envoy::Http::MockAsyncClient> async_client_;
};

// ---------------------------------------------------------------------------
// Start & validation tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, StartFailureReturnsInvalidArgument) {
  EXPECT_CALL(async_client_, start(_, _))
      .WillOnce(Invoke([](Envoy::Http::AsyncClient::StreamCallbacks& cb,
                          const Envoy::Http::AsyncClient::StreamOptions&) {
        cb.onReset();
        return nullptr;
      }));

  auto result = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  EXPECT_THAT(result, HasStatusCode(absl::StatusCode::kInvalidArgument));
}

TEST_F(HttpClientCoroutineTest, SendHeadersNullResetsAndReturnsInvalidArgument) {
  auto holder = expectStartStream();
  expectResetOnStream(*holder);

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);

  auto res = std::move(stream_or->sender).sendHeaders(nullptr);
  EXPECT_THAT(res, HasStatusCode(absl::StatusCode::kInvalidArgument));
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, SendFinalHeadersNullResetsAndReturnsInvalidArgument) {
  auto holder = expectStartStream();
  expectResetOnStream(*holder);

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);

  auto status = std::move(stream_or->sender).sendFinalHeaders(nullptr);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInvalidArgument));
  holder->destroyStream();
}

// ---------------------------------------------------------------------------
// Full-duplex streaming tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, HeaderOnlyRequestAndHeaderOnlyResponse) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto task = [&]() -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto stream,
                        start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
    CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders("/get")));

    ASSIGN_OR_CO_RETURN(auto resp_headers, co_await std::move(stream.reader).getHeaders());
    EXPECT_EQ("204", resp_headers.headers->getStatusValue());

    // Header-only response: getData() immediately returns nullptr on repeated calls.
    ASSIGN_OR_CO_RETURN(auto chunk1, co_await resp_headers.reader.getData());
    EXPECT_EQ(chunk1, nullptr);
    ASSIGN_OR_CO_RETURN(auto chunk2, co_await resp_headers.reader.getData());
    EXPECT_EQ(chunk2, nullptr);

    ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(resp_headers.reader).getTrailers());
    EXPECT_EQ(trailers, nullptr);
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> result;
  auto handle =
      launch(task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
  EXPECT_FALSE(result.has_value());

  holder->deliverHeaders("204", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, StreamingRequestAndResponseWithTrailers) {
  auto holder = expectStartStream();
  std::string sent_body;
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendData(_, false))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_body += data.toString();
        data.drain(data.length());
      }));
  EXPECT_CALL(*holder->stream, sendData(_, true))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_body += data.toString();
        data.drain(data.length());
      }));

  auto task = [&]() -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto stream,
                        start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
    ASSIGN_OR_CO_RETURN(auto data_sender,
                        std::move(stream.sender).sendHeaders(makeRequestHeaders("/upload")));

    // sendData(nullptr) checks stream state and does not invoke AsyncClient::Stream::sendData.
    CO_RETURN_IF_ERROR(co_await data_sender.sendData(nullptr));
    CO_RETURN_IF_ERROR(co_await data_sender.sendData(makeBuffer("hello ")));
    CO_RETURN_IF_ERROR(co_await std::move(data_sender).sendFinalData(makeBuffer("world")));

    ASSIGN_OR_CO_RETURN(auto resp_headers, co_await std::move(stream.reader).getHeaders());
    EXPECT_EQ("200", resp_headers.headers->getStatusValue());

    std::string received_body;
    while (true) {
      ASSIGN_OR_CO_RETURN(auto chunk, co_await resp_headers.reader.getData());
      if (chunk == nullptr) {
        break;
      }
      received_body += chunk->toString();
    }
    EXPECT_EQ("part1-part2", received_body);

    ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(resp_headers.reader).getTrailers());
    EXPECT_NE(trailers, nullptr);
    if (trailers != nullptr) {
      EXPECT_EQ(
          "ok",
          trailers->get(Envoy::Http::LowerCaseString("x-status"))[0]->value().getStringView());
    }
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> result;
  auto handle =
      launch(task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
  EXPECT_EQ("hello world", sent_body);
  EXPECT_FALSE(result.has_value());

  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("part1-", /*end_stream=*/false);
  holder->deliverData("part2", /*end_stream=*/false);
  holder->deliverTrailers("x-status", "ok");
  holder->deliverComplete();

  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, SendFinalDataNullAndSendTrailersVariants) {
  // 1. sendFinalData(nullptr) sends empty buffer with end_stream=true.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, true))
        .WillOnce(Invoke([](Buffer::Instance& data, bool) { EXPECT_EQ(0, data.length()); }));

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      ASSIGN_OR_CO_RETURN(auto sender, std::move(stream.sender).sendHeaders(makeRequestHeaders()));
      CO_RETURN_IF_ERROR(co_await std::move(sender).sendFinalData(nullptr));
      ASSIGN_OR_CO_RETURN(auto resp, co_await std::move(stream.reader).getFullResponse());
      EXPECT_EQ("200", resp->headers().getStatusValue());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto handle = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    EXPECT_OK(*result);
    holder->destroyStream();
  }

  // 2. sendTrailers(non-null) calls stream->sendTrailers().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendTrailers(_))
        .WillOnce(Invoke([](Envoy::Http::RequestTrailerMap& trailers) {
          EXPECT_EQ(
              "1", trailers.get(Envoy::Http::LowerCaseString("x-end"))[0]->value().getStringView());
        }));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    auto req_trailers = Envoy::Http::RequestTrailerMapImpl::create();
    req_trailers->addCopy(Envoy::Http::LowerCaseString("x-end"), "1");
    EXPECT_OK(std::move(*sender_or).sendTrailers(std::move(req_trailers)));

    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    holder->destroyStream();
  }

  // 3. sendTrailers(nullptr) sends empty buffer with end_stream=true.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, true))
        .WillOnce(Invoke([](Buffer::Instance& data, bool) { EXPECT_EQ(0, data.length()); }));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    EXPECT_OK(std::move(*sender_or).sendTrailers(nullptr));

    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, ConcurrentFullDuplexProducerAndConsumer) {
  auto holder = expectStartStream();
  std::vector<std::string> sent_chunks;
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendData(_, false))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_chunks.push_back(data.toString());
        data.drain(data.length());
        // Push over high watermark so producer suspends on next chunk.
        holder->aboveHighWatermark();
      }));
  EXPECT_CALL(*holder->stream, sendData(_, true))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_chunks.push_back(data.toString());
        data.drain(data.length());
      }));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto data_sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/duplex"));
  ASSERT_OK(data_sender_or);

  std::optional<absl::Status> writer_result;
  auto writer_task = [](RequestDataSender sender) -> Task<absl::Status> {
    CO_RETURN_IF_ERROR(co_await sender.sendData(makeBuffer("req1")));
    CO_RETURN_IF_ERROR(co_await std::move(sender).sendFinalData(makeBuffer("req2")));
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> reader_result;
  std::string received;
  auto reader_task = [&](ResponseHeadersReader reader) -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
    while (true) {
      ASSIGN_OR_CO_RETURN(auto chunk, co_await headers_res.reader.getData());
      if (chunk == nullptr) {
        break;
      }
      received += chunk->toString();
    }
    co_return absl::OkStatus();
  };

  auto writer_handle = launch(
      writer_task(std::move(*data_sender_or)), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);
  auto reader_handle = launch(
      reader_task(std::move(stream_or->reader)), executor_,
      [&](absl::Status s) { reader_result = std::move(s); }, StartMode::Inline);

  // Writer sent req1 and is suspended on high watermark; reader is suspended on headers.
  EXPECT_EQ(sent_chunks, std::vector<std::string>{"req1"});
  EXPECT_FALSE(writer_result.has_value());
  EXPECT_FALSE(reader_result.has_value());

  // Deliver response headers and first chunk while writer is still paused.
  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("resp1-", /*end_stream=*/false);
  EXPECT_EQ("resp1-", received);
  EXPECT_FALSE(writer_result.has_value());

  // Relieve write backpressure; resumption yields off the watermark stack until executor drains.
  holder->belowLowWatermark();
  EXPECT_FALSE(writer_result.has_value());
  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_OK(*writer_result);
  EXPECT_EQ(sent_chunks, (std::vector<std::string>{"req1", "req2"}));

  // Finish response.
  holder->deliverData("resp2", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(reader_result.has_value());
  EXPECT_OK(*reader_result);
  EXPECT_EQ("resp1-resp2", received);
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, ImmediatePathWhenResponseArrivesBeforeAwait) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  // Deliver full response before any coroutine awaits on reader.
  holder->deliverHeaders("200", /*end_stream=*/false);
  holder->deliverData("chunk1", /*end_stream=*/false);
  holder->deliverData("chunk2", /*end_stream=*/false);
  holder->deliverTrailers("x-trail", "yes");
  holder->deliverComplete();

  auto task = [&](ResponseHeadersReader reader) -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
    EXPECT_EQ("200", headers_res.headers->getStatusValue());
    ASSIGN_OR_CO_RETURN(auto c1, co_await headers_res.reader.getData());
    EXPECT_NE(c1, nullptr);
    if (c1 != nullptr) {
      EXPECT_EQ("chunk1", c1->toString());
    }
    ASSIGN_OR_CO_RETURN(auto c2, co_await headers_res.reader.getData());
    EXPECT_NE(c2, nullptr);
    if (c2 != nullptr) {
      EXPECT_EQ("chunk2", c2->toString());
    }
    ASSIGN_OR_CO_RETURN(auto c3, co_await headers_res.reader.getData());
    EXPECT_EQ(c3, nullptr);
    ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(headers_res.reader).getTrailers());
    EXPECT_NE(trailers, nullptr);
    if (trailers != nullptr) {
      EXPECT_EQ("yes",
                trailers->get(Envoy::Http::LowerCaseString("x-trail"))[0]->value().getStringView());
    }
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> result;
  auto handle = launch(
      task(std::move(stream_or->reader)), executor_, [&](absl::Status s) { result = std::move(s); },
      StartMode::Inline);
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, EmptyOnDataChunksHandledProperly) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto task = [&]() -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto stream,
                        start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
    CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
    ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());

    ASSIGN_OR_CO_RETURN(auto chunk1, co_await headers_res.reader.getData());
    EXPECT_NE(chunk1, nullptr);
    if (chunk1 != nullptr) {
      EXPECT_EQ("data", chunk1->toString());
    }

    ASSIGN_OR_CO_RETURN(auto eof, co_await headers_res.reader.getData());
    EXPECT_EQ(eof, nullptr);
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> result;
  auto handle =
      launch(task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  // Empty non-final chunk must be ignored (does not wake getData with empty chunk).
  holder->deliverData("", /*end_stream=*/false);
  EXPECT_FALSE(result.has_value());

  holder->deliverData("data", /*end_stream=*/false);
  EXPECT_FALSE(result.has_value());

  // Empty final chunk ends body and wakes getData with nullptr.
  holder->deliverData("", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, EarlyGetTrailersDiscardsBufferedAndSubsequentData) {
  // Case 1: trailers arrive after discarded data.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    // Buffer headers and an unread data chunk before awaiting.
    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("buffered-discard", /*end_stream=*/false);

    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> result;
    auto task = [](ResponseHeadersReader reader)
        -> Task<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> {
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
      co_return co_await std::move(headers_res.reader).getTrailers();
    };

    auto handle = launch(
        task(std::move(stream_or->reader)), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) { result = std::move(r); },
        StartMode::Inline);
    EXPECT_FALSE(result.has_value());

    // Subsequent data chunks are drained and discarded.
    holder->deliverData("more-discard", /*end_stream=*/false);
    EXPECT_FALSE(result.has_value());

    holder->deliverTrailers("x-done", "true");
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    ASSERT_NE(**result, nullptr);
    EXPECT_EQ("true",
              (**result)->get(Envoy::Http::LowerCaseString("x-done"))[0]->value().getStringView());
    holder->destroyStream();
  }

  // Case 2: onData(..., end_stream=true) with no trailers wakes getTrailers with nullptr.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> result;
    auto task = [](ResponseHeadersReader reader)
        -> Task<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> {
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
      co_return co_await std::move(headers_res.reader).getTrailers();
    };

    auto handle = launch(
        task(std::move(stream_or->reader)), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) { result = std::move(r); },
        StartMode::Inline);
    EXPECT_FALSE(result.has_value());

    holder->deliverData("discard-final", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ(**result, nullptr);
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, GetTrailersWakesConcurrentGetDataAndLazyGetDataAfterTrailers) {
  // Case 1: getData() suspended when getTrailers() starts -> wakes getData() with nullptr.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());

    std::optional<absl::StatusOr<Buffer::InstancePtr>> data_result;
    auto data_handle = launch(
        data_reader->getData(), executor_,
        [&](absl::StatusOr<Buffer::InstancePtr> r) { data_result = std::move(r); },
        StartMode::Inline);
    EXPECT_FALSE(data_result.has_value());

    // Starting getTrailers() immediately wakes the suspended getData() with nullptr.
    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> trailers_result;
    auto trailers_handle = launch(
        std::move(*data_reader).getTrailers(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) {
          trailers_result = std::move(r);
        },
        StartMode::Inline);
    ASSERT_TRUE(data_result.has_value());
    ASSERT_OK(*data_result);
    EXPECT_EQ(**data_result, nullptr);
    EXPECT_FALSE(trailers_result.has_value());

    holder->deliverData("ignored", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(trailers_result.has_value());
    ASSERT_OK(*trailers_result);
    EXPECT_EQ(**trailers_result, nullptr);
    holder->destroyStream();
  }

  // Case 2: lazy getData() task awaited after getTrailers() started discarding returns nullptr.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());

    // Create a lazy getData() task before consuming the reader via getTrailers().
    auto lazy_data_task = data_reader->getData();

    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> trailers_result;
    auto trailers_handle = launch(
        std::move(*data_reader).getTrailers(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) {
          trailers_result = std::move(r);
        },
        StartMode::Inline);
    EXPECT_FALSE(trailers_result.has_value());

    // Launching the stale lazy getData() task immediately completes with nullptr instead of
    // hanging forever while discarding.
    std::optional<absl::StatusOr<Buffer::InstancePtr>> data_result;
    auto data_handle = launch(
        std::move(lazy_data_task), executor_,
        [&](absl::StatusOr<Buffer::InstancePtr> r) { data_result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(data_result.has_value());
    ASSERT_OK(*data_result);
    EXPECT_EQ(**data_result, nullptr);

    holder->deliverTrailers("x-t", "v");
    holder->deliverComplete();
    ASSERT_TRUE(trailers_result.has_value());
    ASSERT_OK(*trailers_result);
    ASSERT_NE(**trailers_result, nullptr);
    holder->destroyStream();
  }
}

// ---------------------------------------------------------------------------
// Write & receive backpressure tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, WriteBackpressureNestedWatermarks) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  int send_count = 0;
  EXPECT_CALL(*holder->stream, sendData(_, false))
      .Times(2)
      .WillRepeatedly(Invoke([&](Buffer::Instance& data, bool) {
        ++send_count;
        data.drain(data.length());
      }));
  EXPECT_CALL(*holder->stream, sendData(_, true))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        ++send_count;
        data.drain(data.length());
      }));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
  ASSERT_OK(sender_or);

  // Trigger nested high watermarks (e.g., stream + connection).
  holder->aboveHighWatermark();
  holder->aboveHighWatermark();

  std::optional<absl::Status> result;
  auto task = [](RequestDataSender sender) -> Task<absl::Status> {
    CO_RETURN_IF_ERROR(co_await sender.sendData(makeBuffer("a")));
    CO_RETURN_IF_ERROR(co_await sender.sendData(makeBuffer("b")));
    CO_RETURN_IF_ERROR(co_await std::move(sender).sendFinalData(makeBuffer("c")));
    co_return absl::OkStatus();
  };

  auto handle = launch(
      task(std::move(*sender_or)), executor_, [&](absl::Status s) { result = std::move(s); },
      StartMode::Inline);
  EXPECT_EQ(0, send_count);
  EXPECT_FALSE(result.has_value());

  // First low watermark still leaves count == 1.
  holder->belowLowWatermark();
  executor_->drain();
  EXPECT_EQ(0, send_count);

  // Second low watermark drops count to 0 and schedules resumption.
  holder->belowLowWatermark();
  EXPECT_EQ(0, send_count);
  executor_->drain();
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);
  EXPECT_EQ(3, send_count);

  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, SendFinalDataNullDoesNotWaitOnHighWatermark) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendData(_, true));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
  ASSERT_OK(sender_or);

  holder->aboveHighWatermark();

  std::optional<absl::Status> result;
  auto handle = launch(
      std::move(*sender_or).sendFinalData(nullptr), executor_,
      [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
  ASSERT_TRUE(result.has_value());
  EXPECT_OK(*result);

  holder->belowLowWatermark();
  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, ResetAndCompleteWhileSuspendedOnWriteWatermark) {
  // 1. Reset while suspended on write watermark (draining watermark before onReset) -> Aborted.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    holder->aboveHighWatermark();

    std::optional<absl::Status> result;
    auto handle = launch(
        sender_or->sendData(makeBuffer("x")), executor_,
        [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    EXPECT_FALSE(result.has_value());

    // deliverReset() drains watermarks before invoking onReset(). The writer must yield and
    // observe AbortedError rather than sending on the teardown stack.
    holder->deliverReset();
    EXPECT_FALSE(result.has_value());
    executor_->drain();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 2. Early response while suspended on write watermark (draining watermark before final
  //    onHeaders + onComplete) -> FailedPreconditionError, and response remains readable.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    holder->aboveHighWatermark();

    std::optional<absl::Status> write_result;
    auto handle = launch(
        std::move(*sender_or).sendFinalData(makeBuffer("x")), executor_,
        [&](absl::Status s) { write_result = std::move(s); }, StartMode::Inline);
    EXPECT_FALSE(write_result.has_value());

    holder->deliverHeaders("413", /*end_stream=*/true);
    holder->deliverComplete();
    EXPECT_FALSE(write_result.has_value());
    executor_->drain();
    ASSERT_TRUE(write_result.has_value());
    EXPECT_THAT(*write_result, HasStatusCode(absl::StatusCode::kFailedPrecondition));

    // Reader still receives the early 413 response.
    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> read_result;
    auto read_handle = launch(
        std::move(stream_or->reader).getFullResponse(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { read_result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(read_result.has_value());
    ASSERT_OK(*read_result);
    EXPECT_EQ("413", read_result->value()->headers().getStatusValue());
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, TwoCoroutineDuplexTeardownWhileBlocked) {
  // 1. Reader drops handle while writer is suspended on high watermark -> writer observes Aborted.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    holder->aboveHighWatermark();

    std::optional<absl::Status> writer_result;
    auto writer_handle = launch(
        std::move(*sender_or).sendFinalData(makeBuffer("blocked")), executor_,
        [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);
    EXPECT_FALSE(writer_result.has_value());

    {
      auto drop_reader = std::move(stream_or->reader);
    }
    // No sendData() call on teardown stack; writer wakes on next drain with AbortedError.
    executor_->drain();
    ASSERT_TRUE(writer_result.has_value());
    EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 2. Writer drops unfinished sender while reader is suspended in getData() -> reader observes
  //    AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    std::optional<absl::Status> reader_result;
    auto reader_task = [](ResponseHeadersReader reader) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto chunk, co_await headers_res.reader.getData());
      (void)chunk;
      co_return absl::OkStatus();
    };
    auto reader_handle = launch(
        reader_task(std::move(stream_or->reader)), executor_,
        [&](absl::Status s) { reader_result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/false);
    EXPECT_FALSE(reader_result.has_value());

    // Dropping unfinished sender resets the stream and wakes the suspended reader.
    {
      auto drop_sender = std::move(*sender_or);
    }
    ASSERT_TRUE(reader_result.has_value());
    EXPECT_THAT(*reader_result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, ReceiveSideDownstreamWatermarkPushback) {
  // 1. High/low watermark transitions as response chunks are queued and read.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    Envoy::Http::AsyncClient::StreamOptions options;
    options.setBufferLimit(16);
    auto stream_or = start(async_client_, options);
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    StrictMock<Envoy::Http::MockDownstreamWatermarkCallbacks> downstream_cb;
    holder->watermark_callbacks->addDownstreamWatermarkCallbacks(downstream_cb);

    holder->deliverHeaders("200", /*end_stream=*/false);
    // 10 bytes < 16: still below high watermark.
    holder->deliverData(std::string(10, 'a'), /*end_stream=*/false);
    // +6 bytes = 16 >= 16: crosses high watermark once.
    EXPECT_CALL(downstream_cb, onAboveWriteBufferHighWatermark());
    holder->deliverData(std::string(6, 'b'), /*end_stream=*/false);
    // +4 bytes = 20: already above, no duplicate callback.
    holder->deliverData(std::string(4, 'c'), /*end_stream=*/true);
    holder->deliverComplete();

    // Reading first 10-byte chunk leaves 10 bytes > 8 (low watermark): still above.
    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto c1, co_await hdrs.reader.getData());
      EXPECT_NE(c1, nullptr);
      if (c1 != nullptr) {
        EXPECT_EQ(10, c1->length());
      }
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());

    // Reading second 6-byte chunk leaves 4 bytes <= 8: fires below-low watermark once.
    EXPECT_CALL(downstream_cb, onBelowWriteBufferLowWatermark());
    auto read_rest = [](ResponseDataReader reader) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto c2, co_await reader.getData());
      EXPECT_NE(c2, nullptr);
      ASSIGN_OR_CO_RETURN(auto c3, co_await reader.getData());
      EXPECT_NE(c3, nullptr);
      ASSIGN_OR_CO_RETURN(auto eof, co_await reader.getData());
      EXPECT_EQ(eof, nullptr);
      co_return absl::OkStatus();
    };
    auto rh = launch(
        read_rest(std::move(*data_reader)), executor_, [](absl::Status s) { EXPECT_OK(s); },
        StartMode::Inline);

    holder->watermark_callbacks->removeDownstreamWatermarkCallbacks(downstream_cb);
    holder->destroyStream();
  }

  // 2. Replay on addDownstreamWatermarkCallbacks, relief on getTrailers() discard, and no
  //    below-low call on removeDownstreamWatermarkCallbacks.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    Envoy::Http::AsyncClient::StreamOptions options;
    options.setBufferLimit(16);
    auto stream_or = start(async_client_, options);
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData(std::string(20, 'x'), /*end_stream=*/false);

    // Registering callbacks while already above high watermark replays above-high immediately.
    StrictMock<Envoy::Http::MockDownstreamWatermarkCallbacks> downstream_cb;
    EXPECT_CALL(downstream_cb, onAboveWriteBufferHighWatermark());
    holder->watermark_callbacks->addDownstreamWatermarkCallbacks(downstream_cb);

    // Calling getTrailers() discards queued bytes and relieves downstream backpressure.
    EXPECT_CALL(downstream_cb, onBelowWriteBufferLowWatermark());
    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> trailers_result;
    auto task = [](ResponseHeadersReader reader)
        -> Task<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      co_return co_await std::move(hdrs.reader).getTrailers();
    };
    auto th = launch(
        task(std::move(stream_or->reader)), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) {
          trailers_result = std::move(r);
        },
        StartMode::Inline);

    holder->watermark_callbacks->removeDownstreamWatermarkCallbacks(downstream_cb);
    holder->deliverData("", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(trailers_result.has_value());
    ASSERT_OK(*trailers_result);
    holder->destroyStream();
  }

  // 3. buffer_limit == 0 disables receive-side watermark callbacks.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    Envoy::Http::AsyncClient::StreamOptions options;
    options.setBufferLimit(0);
    auto stream_or = start(async_client_, options);
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    StrictMock<Envoy::Http::MockDownstreamWatermarkCallbacks> downstream_cb;
    holder->watermark_callbacks->addDownstreamWatermarkCallbacks(downstream_cb);
    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData(std::string(128 * 1024, 'z'), /*end_stream=*/true);
    holder->deliverComplete();
    holder->watermark_callbacks->removeDownstreamWatermarkCallbacks(downstream_cb);
    holder->destroyStream();
  }
}

// ---------------------------------------------------------------------------
// Early responses, inline replies & resets
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, SynchronousLocalReplyInSendFinalHeaders) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true))
      .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) {
        holder->deliverHeaders("503", /*end_stream=*/false);
        holder->deliverData("no healthy upstream", /*end_stream=*/true);
        holder->deliverComplete();
      }));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

  // Local reply populates responseCode() on StreamInfo even when Router did not set it.
  EXPECT_EQ(503, stream_or->stream_info.streamInfo().responseCode());
  EXPECT_TRUE(stream_or->stream_info.streamInfo().requestComplete().has_value());

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> resp;
  auto handle = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { resp = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(resp.has_value());
  ASSERT_OK(*resp);
  EXPECT_EQ("503", resp->value()->headers().getStatusValue());
  EXPECT_EQ("no healthy upstream", resp->value()->bodyAsString());
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, EarlyServerResponsePreservedWhenUnfinishedSenderDestroyed) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  // No reset() call expected when unfinished sender is destroyed after early completion!

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
  ASSERT_OK(sender_or);

  // Server sends early complete response before client finishes sending.
  holder->deliverHeaders("401", /*end_stream=*/false);
  holder->deliverData("unauthorized", /*end_stream=*/true);
  holder->deliverComplete();

  // Subsequent sendData/sendTrailers return FailedPreconditionError.
  std::optional<absl::Status> send_status;
  auto h = launch(
      sender_or->sendData(makeBuffer("body")), executor_,
      [&](absl::Status s) { send_status = std::move(s); }, StartMode::Inline);
  ASSERT_TRUE(send_status.has_value());
  EXPECT_THAT(*send_status, HasStatusCode(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(std::move(*sender_or).sendTrailers(nullptr),
              HasStatusCode(absl::StatusCode::kFailedPrecondition));

  // Reader still gets the full 401 response.
  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> resp;
  auto rh = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { resp = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(resp.has_value());
  ASSERT_OK(*resp);
  EXPECT_EQ("401", resp->value()->headers().getStatusValue());
  EXPECT_EQ("unauthorized", resp->value()->bodyAsString());
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, SendDataNullChecksStreamState) {
  // 1. sendData(nullptr) on reset stream returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    holder->deliverReset();

    std::optional<absl::Status> status;
    auto h = launch(
        sender_or->sendData(nullptr), executor_, [&](absl::Status s) { status = std::move(s); },
        StartMode::Inline);
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 2. sendData(nullptr) on early-completed stream returns FailedPreconditionError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    holder->deliverHeaders("401", /*end_stream=*/true);
    holder->deliverComplete();

    std::optional<absl::Status> status;
    auto h = launch(
        sender_or->sendData(nullptr), executor_, [&](absl::Status s) { status = std::move(s); },
        StartMode::Inline);
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, HasStatusCode(absl::StatusCode::kFailedPrecondition));
    holder->destroyStream();
  }

  // 3. sendData(nullptr) on a pre-cancelled coroutine returns CancelledError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    std::optional<absl::Status> status;
    auto h = launch(
        sender_or->sendData(nullptr), executor_, [&](absl::Status s) { status = std::move(s); },
        StartMode::Scheduled);
    h.cancel();
    executor_->drain();
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, HasStatusCode(absl::StatusCode::kCancelled));
    {
      auto drop_sender = std::move(*sender_or);
    }
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, InlineResetDuringSendOperations) {
  // sendHeaders inline reset
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->deliverReset(); }));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    EXPECT_THAT(std::move(stream_or->sender).sendHeaders(makeRequestHeaders()),
                HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // sendFinalHeaders inline reset
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->deliverReset(); }));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    EXPECT_THAT(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()),
                HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // sendData inline reset
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, false)).WillOnce(Invoke([&](Buffer::Instance&, bool) {
      holder->deliverReset();
    }));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    std::optional<absl::Status> status;
    auto h = launch(
        sender_or->sendData(makeBuffer("x")), executor_,
        [&](absl::Status s) { status = std::move(s); }, StartMode::Inline);
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // sendFinalData inline reset
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, true)).WillOnce(Invoke([&](Buffer::Instance&, bool) {
      holder->deliverReset();
    }));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    std::optional<absl::Status> status;
    auto h = launch(
        std::move(*sender_or).sendFinalData(makeBuffer("x")), executor_,
        [&](absl::Status s) { status = std::move(s); }, StartMode::Inline);
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // sendTrailers inline reset
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendTrailers(_))
        .WillOnce(Invoke([&](Envoy::Http::RequestTrailerMap&) { holder->deliverReset(); }));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    EXPECT_THAT(std::move(*sender_or).sendTrailers(Envoy::Http::RequestTrailerMapImpl::create()),
                HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, ResetDiscardsUnreadBufferedResponseAndResetAfterCompleteIgnored) {
  // Reset discards unread headers & data -> getHeaders returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("partial", /*end_stream=*/false);
    holder->deliverReset();

    std::optional<absl::Status> result;
    auto task = [](ResponseHeadersReader reader) -> Task<absl::Status> {
      auto headers_or = co_await std::move(reader).getHeaders();
      co_return headers_or.status();
    };
    auto h = launch(
        task(std::move(stream_or->reader)), executor_,
        [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // Reset after onComplete() is ignored.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    holder->deliverReset();

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> resp;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { resp = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(resp.has_value());
    ASSERT_OK(*resp);
    EXPECT_EQ("200", resp->value()->headers().getStatusValue());
    holder->destroyStream();
  }
}

// ---------------------------------------------------------------------------
// RAII destruction, move-assignment, unawaited task, and cancellation tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, RaiiDestructionResetsUnfinishedHandles) {
  // Destroying unconsumed RequestHeadersSender resets stream.
  {
    auto holder = expectStartStream();
    expectResetOnStream(*holder);
    {
      auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
      ASSERT_OK(stream_or);
    }
    holder->destroyStream();
  }

  // Destroying unfinished RequestDataSender resets stream.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    {
      auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
      ASSERT_OK(sender_or);
    } // sender destroyed unfinished -> reset() called here.
    holder->destroyStream();
  }

  // Destroying unfinished ResponseDataReader resets stream.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<absl::Status> result;
    auto task = [](ResponseHeadersReader reader) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(reader).getHeaders());
      // Drop headers_res.reader while body is still incomplete -> resets stream.
      co_return absl::OkStatus();
    };
    auto h = launch(
        task(std::move(stream_or->reader)), executor_,
        [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_OK(*result);
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, MoveAssignmentResetsPreviousStream) {
  // RequestHeadersSender & ResponseHeadersReader move-assignment.
  {
    auto h2 = expectStartStream();
    auto h1 = expectStartStream();
    expectResetOnStream(*h1);
    expectResetOnStream(*h2);

    {
      auto s1 = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
      auto s2 = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
      ASSERT_OK(s1);
      ASSERT_OK(s2);

      // Move-assigning s2.sender over s1.sender resets h1.
      s1->sender = std::move(s2->sender);
      s1->reader = std::move(s2->reader);

      // Self move-assignment is a safe no-op.
      auto& sender_ref = s1->sender;
      s1->sender = std::move(sender_ref);
      auto& reader_ref = s1->reader;
      s1->reader = std::move(reader_ref);

      h1->destroyStream();
    } // Scope exit resets h2.
    h2->destroyStream();
  }

  // RequestDataSender & ResponseDataReader move-assignment.
  {
    auto h2 = expectStartStream();
    auto h1 = expectStartStream();
    EXPECT_CALL(*h1->stream, sendHeaders(_, false));
    EXPECT_CALL(*h2->stream, sendHeaders(_, false));
    expectResetOnStream(*h1);
    expectResetOnStream(*h2);

    {
      auto s1 = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
      auto s2 = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
      ASSERT_OK(s1);
      ASSERT_OK(s2);
      auto d1 = std::move(s1->sender).sendHeaders(makeRequestHeaders());
      auto d2 = std::move(s2->sender).sendHeaders(makeRequestHeaders());
      ASSERT_OK(d1);
      ASSERT_OK(d2);

      h1->deliverHeaders("200", /*end_stream=*/false);
      h2->deliverHeaders("200", /*end_stream=*/false);

      std::optional<ResponseDataReader> r1;
      std::optional<ResponseDataReader> r2;
      auto grab = [](ResponseHeadersReader reader,
                     std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
        ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
        out.emplace(std::move(hdrs.reader));
        co_return absl::OkStatus();
      };
      auto gh1 = launch(
          grab(std::move(s1->reader), r1), executor_, [](absl::Status s) { EXPECT_OK(s); },
          StartMode::Inline);
      auto gh2 = launch(
          grab(std::move(s2->reader), r2), executor_, [](absl::Status s) { EXPECT_OK(s); },
          StartMode::Inline);
      ASSERT_TRUE(r1.has_value());
      ASSERT_TRUE(r2.has_value());

      // Move-assigning d2 over d1 resets h1.
      *d1 = std::move(*d2);
      *r1 = std::move(*r2);

      h1->destroyStream();
    } // Scope exit destroys d1 and r1, resetting h2.
    h2->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, DroppingUnawaitedTasksResetsStream) {
  // Unawaited getHeaders()
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    {
      auto task = std::move(stream_or->reader).getHeaders();
      (void)task;
    } // Task destroyed unawaited -> resets stream.
    holder->destroyStream();
  }

  // Unawaited getFullResponse()
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    {
      auto task = std::move(stream_or->reader).getFullResponse();
      (void)task;
    }
    holder->destroyStream();
  }

  // Unawaited getTrailers()
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());
    {
      auto task = std::move(*data_reader).getTrailers();
      (void)task;
    }
    holder->destroyStream();
  }

  // Unawaited sendFinalData()
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    {
      auto task = std::move(*sender_or).sendFinalData(makeBuffer("data"));
      (void)task;
    }
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, RootLaunchedConsumingTasksResetBeforeOnDone) {
  // 1. Root-launched getHeaders() cancelled -> reset() has already run inside on_done.
  {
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
        std::move(stream_or->reader).getHeaders(), executor_,
        [&](absl::StatusOr<ResponseHeadersReader::ResponseHeaders> r) {
          EXPECT_THAT(r, HasStatusCode(absl::StatusCode::kCancelled));
          done_saw_reset = reset_called;
        },
        StartMode::Inline);
    h.cancel();
    EXPECT_TRUE(done_saw_reset);
    holder->destroyStream();
  }

  // 2. Root-launched getFullResponse() cancelled -> reset() has already run inside on_done.
  {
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
        std::move(stream_or->reader).getFullResponse(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) {
          EXPECT_THAT(r, HasStatusCode(absl::StatusCode::kCancelled));
          done_saw_reset = reset_called;
        },
        StartMode::Inline);
    h.cancel();
    EXPECT_TRUE(done_saw_reset);
    holder->destroyStream();
  }

  // 3. Root-launched getTrailers() cancelled -> reset() has already run inside on_done.
  {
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
    holder->deliverHeaders("200", /*end_stream=*/false);

    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());

    bool done_saw_reset = false;
    auto h = launch(
        std::move(*data_reader).getTrailers(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) {
          EXPECT_THAT(r, HasStatusCode(absl::StatusCode::kCancelled));
          done_saw_reset = reset_called;
        },
        StartMode::Inline);
    h.cancel();
    EXPECT_TRUE(done_saw_reset);
    holder->destroyStream();
  }

  // 4. Root-launched sendFinalData() cancelled -> reset() has already run inside on_done.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    bool reset_called = false;
    EXPECT_CALL(*holder->stream, reset()).WillOnce(Invoke([&]() {
      reset_called = true;
      holder->deliverReset();
    }));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);
    holder->aboveHighWatermark();

    bool done_saw_reset = false;
    auto h = launch(
        std::move(*sender_or).sendFinalData(makeBuffer("blocked")), executor_,
        [&](absl::Status s) {
          EXPECT_THAT(s, HasStatusCode(absl::StatusCode::kCancelled));
          done_saw_reset = reset_called;
        },
        StartMode::Inline);
    h.cancel();
    EXPECT_TRUE(done_saw_reset);
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, CoroutineCancellationWhileSuspendedResetsStream) {
  // 1. Cancel while suspended in getHeaders().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto handle = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    handle.cancel();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
    holder->destroyStream();
  }

  // 2. Cancel while suspended in getData().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto chunk, co_await headers_res.reader.getData());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto handle = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/false);
    handle.cancel();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
    holder->destroyStream();
  }

  // 3. Cancel while suspended in getTrailers().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(headers_res.reader).getTrailers());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto handle = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/false);
    handle.cancel();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
    holder->destroyStream();
  }

  // 4. Cancel while suspended on write backpressure in sendData().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    expectResetOnStream(*holder);

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      ASSIGN_OR_CO_RETURN(auto sender, std::move(stream.sender).sendHeaders(makeRequestHeaders()));
      holder->aboveHighWatermark();
      CO_RETURN_IF_ERROR(co_await sender.sendData(makeBuffer("blocked")));
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto handle = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    handle.cancel();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, DroppingAllHandlesInsideOnDataBeforeOnCompleteIsSafe) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto task = [&]() -> Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> {
    ASSIGN_OR_CO_RETURN(auto stream,
                        start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
    CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
    co_return co_await std::move(stream.reader).getFullResponse();
  };

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
  auto handle = launch(
      task(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
      StartMode::Inline);

  holder->deliverHeaders("200", /*end_stream=*/false);
  // Resumes coroutine synchronously to completion, destroying all user handles (including
  // StreamInfoHandle) before deliverComplete() runs!
  holder->deliverData("done", /*end_stream=*/true);
  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("done", result->value()->bodyAsString());

  // StreamState must still be alive for onComplete() and must NOT copy StreamInfo on destroy.
  holder->deliverComplete();
  testing::Mock::VerifyAndClearExpectations(holder->stream.get());
  holder->destroyStream();
}

// ---------------------------------------------------------------------------
// getFullResponse() & request() tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, GetFullResponseEnforcesMaxBodySize) {
  // Exact boundary succeeds.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(/*max_body_size=*/10), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("12345", /*end_stream=*/false);
    holder->deliverData("67890", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ("1234567890", result->value()->bodyAsString());
    holder->destroyStream();
  }

  // Exceeding max_body_size resets active stream immediately in onData() -> ResourceExhausted.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(/*max_body_size=*/8), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("12345", /*end_stream=*/false);
    holder->deliverData("6789", /*end_stream=*/false);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
    holder->destroyStream();
  }

  // max_body_size == 0 rejects any non-empty chunk (even with end_stream=true).
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(/*max_body_size=*/0), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("a", /*end_stream=*/true);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
    holder->destroyStream();
  }

  // Pre-queued bytes already exceeding max_body_size fail immediately on getFullResponse() entry.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("already-too-big", /*end_stream=*/false);

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(/*max_body_size=*/5), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
    holder->destroyStream();
  }

  // Overflow arriving while getFullResponse() has already started (before getData() resumes)
  // surfaces ResourceExhaustedError via DataAwaitable::tryImmediate().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));
    expectResetOnStream(*holder);

    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        std::move(stream_or->reader).getFullResponse(/*max_body_size=*/4), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);

    // Deliver headers + overflowing chunk while reader is still awaiting headers/data.
    holder->deliverHeaders("200", /*end_stream=*/false);
    holder->deliverData("12345", /*end_stream=*/false);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, RequestWrapperNullAndLazyStart) {
  // nullptr request returns InvalidArgumentError without calling async_client.start().
  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> null_result;
  auto h1 = launch(
      request(async_client_, nullptr, Envoy::Http::AsyncClient::StreamOptions()), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { null_result = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(null_result.has_value());
  EXPECT_THAT(*null_result, HasStatusCode(absl::StatusCode::kInvalidArgument));

  // Creating Task does not call start() until awaited.
  auto msg = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/lazy"));
  auto task = request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions());

  // Now set expectation and launch with StartMode::Scheduled to verify deferred start as well.
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> lazy_result;
  auto h2 = launch(
      std::move(task), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { lazy_result = std::move(r); },
      StartMode::Scheduled);
  EXPECT_EQ(holder->callbacks, nullptr);
  executor_->drain();
  ASSERT_NE(holder->callbacks, nullptr);

  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  ASSERT_TRUE(lazy_result.has_value());
  ASSERT_OK(*lazy_result);
  EXPECT_EQ("200", lazy_result->value()->headers().getStatusValue());

  // request() drops StreamInfoHandle before awaiting, so destroyStream() must not copy StreamInfo.
  testing::Mock::VerifyAndClearExpectations(holder->stream.get());
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, RequestWrapperWithBodyAndTrailers) {
  auto holder = expectStartStream();
  std::string sent_body;
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  EXPECT_CALL(*holder->stream, sendData(_, false))
      .WillOnce(Invoke([&](Buffer::Instance& data, bool) {
        sent_body = data.toString();
        data.drain(data.length());
      }));
  EXPECT_CALL(*holder->stream, sendTrailers(_))
      .WillOnce(Invoke([](Envoy::Http::RequestTrailerMap& t) {
        EXPECT_EQ("sig", t.get(Envoy::Http::LowerCaseString("x-sig"))[0]->value().getStringView());
      }));

  auto msg = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/full"));
  msg->body().add("payload");
  auto req_trailers = Envoy::Http::RequestTrailerMapImpl::create();
  req_trailers->addCopy(Envoy::Http::LowerCaseString("x-sig"), "sig");
  msg->trailers(std::move(req_trailers));

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
  auto h = launch(
      request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions()), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
      StartMode::Inline);
  EXPECT_EQ("payload", sent_body);
  EXPECT_FALSE(result.has_value());

  holder->deliverHeaders("201", /*end_stream=*/false);
  holder->deliverData("created", /*end_stream=*/false);
  holder->deliverTrailers("x-resp-t", "val");
  holder->deliverComplete();

  ASSERT_TRUE(result.has_value());
  ASSERT_OK(*result);
  EXPECT_EQ("201", result->value()->headers().getStatusValue());
  EXPECT_EQ("created", result->value()->bodyAsString());
  ASSERT_NE(result->value()->trailers(), nullptr);
  EXPECT_EQ("val", result->value()
                       ->trailers()
                       ->get(Envoy::Http::LowerCaseString("x-resp-t"))[0]
                       ->value()
                       .getStringView());
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, RequestWrapperBodyOnlyAndInlineLocalReply) {
  // Body without trailers -> sendData(..., true).
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    EXPECT_CALL(*holder->stream, sendData(_, true))
        .WillOnce(Invoke([](Buffer::Instance& data, bool) {
          EXPECT_EQ("body-only", data.toString());
          data.drain(data.length());
        }));

    auto msg = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/post"));
    msg->body().add("body-only");

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions()),
        executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/true);
    holder->deliverComplete();
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    holder->destroyStream();
  }

  // Inline local reply during sendHeaders skips sendData and returns local reply.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) {
          holder->deliverHeaders("503", /*end_stream=*/false);
          holder->deliverData("local-503", /*end_stream=*/true);
          holder->deliverComplete();
        }));

    auto msg = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/post"));
    msg->body().add("skipped-body");

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions()),
        executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    ASSERT_OK(*result);
    EXPECT_EQ("503", result->value()->headers().getStatusValue());
    EXPECT_EQ("local-503", result->value()->bodyAsString());
    holder->destroyStream();
  }
}

// ---------------------------------------------------------------------------
// StreamInfoHandle tests
// ---------------------------------------------------------------------------

TEST_F(HttpClientCoroutineTest, StreamInfoLiveAndCopiedAfterStreamDestruction) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  // Attach a parent stream info to verify the post-destruction snapshot clears it.
  auto parent_info = std::make_unique<StreamInfo::StreamInfoImpl>(
      Envoy::Http::Protocol::Http2, time_system_, nullptr,
      StreamInfo::FilterState::LifeSpan::FilterChain);
  holder->stream_info.setParentStreamInfo(*parent_info);

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);

  // Exercise copy ctor, copy assign, self copy assign, move ctor, move assign, self move assign.
  StreamInfoHandle info_copy(stream_or->stream_info);
  StreamInfoHandle info_copy2(info_copy);
  info_copy2 = info_copy;
  auto& copy_ref = info_copy2;
  info_copy2 = copy_ref;
  StreamInfoHandle info_moved(std::move(info_copy2));
  info_copy = std::move(info_moved);
  auto& move_ref = info_copy;
  info_copy = std::move(move_ref);
  EXPECT_EQ(nullptr, info_copy.streamInfo().getRequestHeaders());

  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/info-path")));

  // Live StreamInfo has request headers populated immediately.
  ASSERT_NE(nullptr, info_copy.streamInfo().getRequestHeaders());
  EXPECT_EQ("/info-path", info_copy.streamInfo().getRequestHeaders()->getPathValue());

  // Populate fields on live StreamInfo before completion & destruction.
  holder->stream_info.setResponseCode(200);
  holder->stream_info.setResponseCodeDetails("via_upstream");
  holder->stream_info.setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRetryLimitExceeded);
  holder->stream_info.addBytesSent(42);

  time_system_.advanceTimeWait(std::chrono::milliseconds(25));
  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();
  const auto completed_duration = info_copy.streamInfo().requestComplete();
  ASSERT_TRUE(completed_duration.has_value());

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> resp;
  auto h = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { resp = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(resp.has_value());
  ASSERT_OK(*resp);

  // Drop the original handle; info_copy keeps stream_info_handle_count_ == 1.
  {
    auto drop_stream = std::move(*stream_or);
  }

  // Simulate deferredDelete destroying AsyncStreamImpl while info_copy is still held, then
  // destroy parent_info and advance time.
  holder->destroyStream();
  parent_info.reset();
  time_system_.advanceTimeWait(std::chrono::seconds(10));

  // StreamInfoHandle transparently returns the copied snapshot with parentStreamInfo cleared and
  // duration frozen at request completion.
  EXPECT_EQ(200, info_copy.streamInfo().responseCode());
  EXPECT_EQ("via_upstream", info_copy.streamInfo().responseCodeDetails());
  EXPECT_TRUE(info_copy.streamInfo().hasResponseFlag(
      StreamInfo::CoreResponseFlag::UpstreamRetryLimitExceeded));
  EXPECT_EQ(42, info_copy.streamInfo().bytesSent());
  EXPECT_FALSE(info_copy.streamInfo().parentStreamInfo().has_value());
  EXPECT_EQ(completed_duration, info_copy.streamInfo().requestComplete());
  ASSERT_NE(nullptr, info_copy.streamInfo().getRequestHeaders());
  EXPECT_EQ("/info-path", info_copy.streamInfo().getRequestHeaders()->getPathValue());
}

TEST_F(HttpClientCoroutineTest, StreamInfoNotCopiedWhenOnlySenderOrReaderSurvives) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, true));

  auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  ASSERT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()));
  holder->deliverHeaders("200", /*end_stream=*/true);
  holder->deliverComplete();

  // Keep stream_or->reader alive, but drop stream_or->stream_info.
  auto reader = std::move(stream_or->reader);
  {
    auto drop_info = std::move(stream_or->stream_info);
  }

  // No StreamInfoHandle remains, so destroyStream() must NOT touch streamInfo().
  testing::Mock::VerifyAndClearExpectations(holder->stream.get());
  holder->destroyStream();
}

TEST_F(HttpClientCoroutineTest, StreamInfoCopiedOnResetBeforeHeadersSentHasNullRequestHeaders) {
  auto holder = expectStartStream();
  holder->stream_info.setResponseCodeDetails("reset_before_headers");

  std::optional<StreamInfoHandle> info;
  {
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    info.emplace(stream_or->stream_info);
    holder->deliverReset();
  }
  holder->destroyStream();

  EXPECT_EQ("reset_before_headers", info->streamInfo().responseCodeDetails());
  EXPECT_EQ(nullptr, info->streamInfo().getRequestHeaders());
  EXPECT_TRUE(info->streamInfo().requestComplete().has_value());
}

TEST_F(HttpClientCoroutineTest, AsyncResetWhileSuspendedInReaders) {
  // 1. Upstream resets while suspended in getHeaders().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto h = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    EXPECT_FALSE(result.has_value());

    holder->deliverReset();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 2. Upstream resets while suspended in getData().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto chunk, co_await headers_res.reader.getData());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto h = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/false);
    EXPECT_FALSE(result.has_value());

    holder->deliverReset();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 3. Upstream resets while suspended in getTrailers().
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true));

    auto task = [&]() -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto stream,
                          start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
      CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(makeRequestHeaders()));
      ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(stream.reader).getHeaders());
      ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(headers_res.reader).getTrailers());
      co_return absl::OkStatus();
    };

    std::optional<absl::Status> result;
    auto h = launch(
        task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
    holder->deliverHeaders("200", /*end_stream=*/false);
    EXPECT_FALSE(result.has_value());

    holder->deliverReset();
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, OperationsOnAlreadyResetStreamReturnAborted) {
  // 1. sendHeaders() and sendFinalHeaders() after reader resets stream before headers are sent.
  {
    auto holder = expectStartStream();
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    {
      auto drop_reader = std::move(stream_or->reader);
    }
    EXPECT_THAT(std::move(stream_or->sender).sendHeaders(makeRequestHeaders()),
                HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
  {
    auto holder = expectStartStream();
    expectResetOnStream(*holder);
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    {
      auto drop_reader = std::move(stream_or->reader);
    }
    EXPECT_THAT(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders()),
                HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }

  // 2. sendData(), sendFinalData(), sendTrailers(), getData(), getTrailers() after upstream reset.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, false));
    auto stream_or = start(async_client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders());
    ASSERT_OK(sender_or);

    holder->deliverHeaders("200", /*end_stream=*/false);
    std::optional<ResponseDataReader> data_reader;
    auto grab = [](ResponseHeadersReader reader,
                   std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      out.emplace(std::move(hdrs.reader));
      co_return absl::OkStatus();
    };
    auto gh = launch(
        grab(std::move(stream_or->reader), data_reader), executor_,
        [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
    ASSERT_TRUE(data_reader.has_value());

    // Upstream resets while both sender and data_reader are held.
    holder->deliverReset();

    std::optional<absl::Status> send_status;
    auto sh = launch(
        sender_or->sendData(makeBuffer("late")), executor_,
        [&](absl::Status s) { send_status = std::move(s); }, StartMode::Inline);
    ASSERT_TRUE(send_status.has_value());
    EXPECT_THAT(*send_status, HasStatusCode(absl::StatusCode::kAborted));

    EXPECT_THAT(std::move(*sender_or).sendTrailers(nullptr),
                HasStatusCode(absl::StatusCode::kAborted));

    std::optional<absl::StatusOr<Buffer::InstancePtr>> data_status;
    auto dh = launch(
        data_reader->getData(), executor_,
        [&](absl::StatusOr<Buffer::InstancePtr> r) { data_status = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(data_status.has_value());
    EXPECT_THAT(*data_status, HasStatusCode(absl::StatusCode::kAborted));

    std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> trailers_status;
    auto th = launch(
        std::move(*data_reader).getTrailers(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> r) {
          trailers_status = std::move(r);
        },
        StartMode::Inline);
    ASSERT_TRUE(trailers_status.has_value());
    EXPECT_THAT(*trailers_status, HasStatusCode(absl::StatusCode::kAborted));

    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, RequestWrapperStartFailureAndInlineReset) {
  // 1. start() failure propagates InvalidArgumentError.
  {
    EXPECT_CALL(async_client_, start(_, _)).WillOnce(Return(nullptr));
    auto msg = std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/fail-start"));
    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions()),
        executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kInvalidArgument));
  }

  // 2. Inline reset during sendHeaders() inside request() returns AbortedError.
  {
    auto holder = expectStartStream();
    EXPECT_CALL(*holder->stream, sendHeaders(_, true))
        .WillOnce(Invoke([&](Envoy::Http::RequestHeaderMap&, bool) { holder->deliverReset(); }));
    auto msg =
        std::make_unique<Envoy::Http::RequestMessageImpl>(makeRequestHeaders("/inline-reset"));
    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
    auto h = launch(
        request(async_client_, std::move(msg), Envoy::Http::AsyncClient::StreamOptions()),
        executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(result.has_value());
    EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kAborted));
    holder->destroyStream();
  }
}

TEST_F(HttpClientCoroutineTest, SendFinalDataCancelledWhileSuspendedOnWriteWatermark) {
  auto holder = expectStartStream();
  EXPECT_CALL(*holder->stream, sendHeaders(_, false));
  expectResetOnStream(*holder);

  auto task = [&]() -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto stream,
                        start(async_client_, Envoy::Http::AsyncClient::StreamOptions()));
    ASSIGN_OR_CO_RETURN(auto sender, std::move(stream.sender).sendHeaders(makeRequestHeaders()));
    holder->aboveHighWatermark();
    CO_RETURN_IF_ERROR(co_await std::move(sender).sendFinalData(makeBuffer("final")));
    co_return absl::OkStatus();
  };

  std::optional<absl::Status> result;
  auto handle =
      launch(task(), executor_, [&](absl::Status s) { result = std::move(s); }, StartMode::Inline);
  EXPECT_FALSE(result.has_value());

  handle.cancel();
  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kCancelled));
  holder->destroyStream();
}

// ---------------------------------------------------------------------------
// Real Http::AsyncClientImpl regression tests
// ---------------------------------------------------------------------------

class HttpClientAsyncClientImplTest : public testing::Test {
public:
  HttpClientAsyncClientImplTest()
      : executor_(std::make_shared<ManualExecutor>()), http_context_(stats_store_.symbolTable()),
        router_context_(stats_store_.symbolTable()),
        router_config_(std::make_shared<Router::FilterConfig>(
            factory_context_, *stats_store_.rootScope(), http_context_.asyncClientStatPrefix(),
            *stats_store_.rootScope(), cm_, factory_context_.runtime(),
            factory_context_.api().randomGenerator(),
            Router::ShadowWriterPtr{new NiceMock<Router::MockShadowWriter>()}, true, false, false,
            false, false, false, false, Protobuf::RepeatedPtrField<std::string>{},
            dispatcher_.timeSource(), http_context_, router_context_)),
        client_(std::make_unique<Envoy::Http::AsyncClientImpl>(
            cm_.thread_local_cluster_.cluster_.info_, dispatcher_, router_config_)) {
    ON_CALL(*cm_.thread_local_cluster_.conn_pool_.host_, locality())
        .WillByDefault(ReturnRef(envoy::config::core::v3::Locality().default_instance()));
    cm_.initializeThreadLocalClusters({"fake_cluster"});
    ON_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillByDefault([this] {
      return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
    });
  }

  ~HttpClientAsyncClientImplTest() override {
    client_.reset();
    dispatcher_.clearDeferredDeleteList();
  }

  void expectPoolReady() {
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
        .WillOnce([this](Envoy::Http::ResponseDecoder& decoder,
                         Envoy::Http::ConnectionPool::Callbacks& callbacks,
                         const Envoy::Http::ConnectionPool::Instance::StreamOptions&)
                      -> Envoy::Http::ConnectionPool::Cancellable* {
          response_decoder_ = &decoder;
          callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                upstream_stream_info_, {});
          return nullptr;
        });
  }

  Envoy::Http::MockStream& upstreamStream() {
    return dynamic_cast<Envoy::Http::MockStream&>(stream_encoder_.getStream());
  }

  std::shared_ptr<ManualExecutor> executor_;
  Stats::MockIsolatedStatsStore stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  NiceMock<Upstream::MockClusterManager>& cm_{factory_context_.cluster_manager_};
  NiceMock<Event::MockDispatcher>& dispatcher_{factory_context_.dispatcher_};
  NiceMock<Envoy::Http::MockRequestEncoder> stream_encoder_;
  NiceMock<StreamInfo::MockStreamInfo> upstream_stream_info_;
  Envoy::Http::ResponseDecoder* response_decoder_{nullptr};
  Envoy::Http::ContextImpl http_context_;
  Router::ContextImpl router_context_;
  Router::FilterConfigSharedPtr router_config_;
  std::unique_ptr<Envoy::Http::AsyncClientImpl> client_;
};

TEST_F(HttpClientAsyncClientImplTest, ReaderDropWhileWriterBlockedOnHighWatermark) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/upload"));
  ASSERT_OK(sender_or);

  upstreamStream().runHighWatermarkCallbacks();

  std::optional<absl::Status> writer_result;
  auto writer_handle = launch(
      std::move(*sender_or).sendFinalData(makeBuffer("payload")), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);
  EXPECT_FALSE(writer_result.has_value());

  // Dropping reader invokes AsyncStreamImpl::reset() -> UpstreamRequest::cleanUp() drains
  // high watermarks before onReset(). The writer must not call encodeData() on the teardown stack.
  {
    auto drop_reader = std::move(stream_or->reader);
  }
  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kAborted));
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, AsyncClientDestructionWhileWriterBlockedOnHighWatermark) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/upload"));
  ASSERT_OK(sender_or);

  upstreamStream().runHighWatermarkCallbacks();

  std::optional<absl::Status> writer_result;
  auto writer_handle = launch(
      sender_or->sendData(makeBuffer("payload")), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);
  EXPECT_FALSE(writer_result.has_value());

  // Destroying AsyncClientImpl resets all active streams, draining watermarks before onReset().
  client_.reset();
  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kAborted));
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, EarlyUpstreamCompleteWhileWriterBlockedOnHighWatermark) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/upload"));
  ASSERT_OK(sender_or);

  upstreamStream().runHighWatermarkCallbacks();

  std::optional<absl::Status> writer_result;
  auto writer_handle = launch(
      std::move(*sender_or).sendFinalData(makeBuffer("payload")), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);
  EXPECT_FALSE(writer_result.has_value());

  // Upstream completes early with 413; UpstreamRequest::cleanUp() drains watermarks before
  // delivering headers and onComplete().
  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("413"), /*end_stream=*/true);

  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kFailedPrecondition));

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> read_result;
  auto reader_handle = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { read_result = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(read_result.has_value());
  ASSERT_OK(*read_result);
  EXPECT_EQ("413", read_result->value()->headers().getStatusValue());
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, UpstreamResetBeforeHeadersWhileWriterBlockedOnHighWatermark) {
  // Reset before response headers -> Router drains watermarks and sends 503 local reply.
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/upload"));
  ASSERT_OK(sender_or);

  upstreamStream().runHighWatermarkCallbacks();

  std::optional<absl::Status> writer_result;
  auto writer_handle = launch(
      sender_or->sendData(makeBuffer("payload")), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);

  upstreamStream().resetStream(Envoy::Http::StreamResetReason::RemoteReset);
  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kFailedPrecondition));

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> read_result;
  auto reader_handle = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { read_result = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(read_result.has_value());
  ASSERT_OK(*read_result);
  EXPECT_EQ("503", read_result->value()->headers().getStatusValue());
  EXPECT_EQ(503, stream_or->stream_info.streamInfo().responseCode());
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, UpstreamResetAfterHeadersWhileWriterBlockedOnHighWatermark) {
  // Reset after response headers -> Router drains watermarks and invokes onReset().
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(stream_encoder_, encodeData(_, _)).Times(0);

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  auto sender_or = std::move(stream_or->sender).sendHeaders(makeRequestHeaders("/upload"));
  ASSERT_OK(sender_or);

  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/false);
  upstreamStream().runHighWatermarkCallbacks();

  std::optional<absl::Status> writer_result;
  auto writer_handle = launch(
      sender_or->sendData(makeBuffer("payload")), executor_,
      [&](absl::Status s) { writer_result = std::move(s); }, StartMode::Inline);

  upstreamStream().resetStream(Envoy::Http::StreamResetReason::RemoteReset);
  executor_->drain();
  ASSERT_TRUE(writer_result.has_value());
  EXPECT_THAT(*writer_result, HasStatusCode(absl::StatusCode::kAborted));
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, SynchronousLocalReplyAndResetInsideOnHeaders) {
  // No healthy upstream -> Router synchronously sends a 503 local reply in sendHeaders().
  ON_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillByDefault([] {
    return Upstream::HostSelectionResponse{nullptr};
  });

  // 1. Reading full synchronous 503 local reply populates responseCode() on StreamInfo.
  {
    auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);
    EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/no-host")));
    EXPECT_EQ(503, stream_or->stream_info.streamInfo().responseCode());
    EXPECT_TRUE(stream_or->stream_info.streamInfo().requestComplete().has_value());

    std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> read_result;
    auto reader_handle = launch(
        std::move(stream_or->reader).getFullResponse(), executor_,
        [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { read_result = std::move(r); },
        StartMode::Inline);
    ASSERT_TRUE(read_result.has_value());
    ASSERT_OK(*read_result);
    EXPECT_EQ("503", read_result->value()->headers().getStatusValue());
    dispatcher_.clearDeferredDeleteList();
  }

  // 2. Dropping ResponseDataReader inside synchronous onHeaders() resets the local reply cleanly.
  {
    auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
    ASSERT_OK(stream_or);

    std::optional<absl::Status> reader_result;
    auto reader_task = [](ResponseHeadersReader reader) -> Task<absl::Status> {
      ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
      EXPECT_EQ("503", hdrs.headers->getStatusValue());
      // Drop hdrs.reader immediately while local reply body is still pending.
      co_return absl::OkStatus();
    };
    auto reader_handle = launch(
        reader_task(std::move(stream_or->reader)), executor_,
        [&](absl::Status s) { reader_result = std::move(s); }, StartMode::Inline);
    EXPECT_FALSE(reader_result.has_value());

    // sendFinalHeaders() triggers synchronous local reply headers -> resumes reader -> drops
    // ResponseDataReader -> calls reset() inside onHeaders().
    EXPECT_THAT(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/no-host")),
                HasStatusCode(absl::StatusCode::kAborted));
    ASSERT_TRUE(reader_result.has_value());
    EXPECT_OK(*reader_result);
    dispatcher_.clearDeferredDeleteList();
  }
}

TEST_F(HttpClientAsyncClientImplTest, DeferredDeleteStreamInfoSnapshotClearsParentContext) {
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, true));

  auto parent_info = std::make_unique<StreamInfo::StreamInfoImpl>(
      Envoy::Http::Protocol::Http2, dispatcher_.timeSource(), nullptr,
      StreamInfo::FilterState::LifeSpan::FilterChain);
  Envoy::Http::AsyncClient::StreamOptions options;
  options.setParentContext(Envoy::Http::AsyncClient::ParentContext{parent_info.get()});

  auto stream_or = start(*client_, options);
  ASSERT_OK(stream_or);
  StreamInfoHandle info_handle = stream_or->stream_info;

  EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/snapshot")));
  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/true);

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> resp;
  auto reader_handle = launch(
      std::move(stream_or->reader).getFullResponse(), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { resp = std::move(r); },
      StartMode::Inline);
  ASSERT_TRUE(resp.has_value());
  ASSERT_OK(*resp);

  // Destroy the real AsyncStreamImpl via deferredDelete, then destroy parent_info.
  {
    auto drop_stream = std::move(*stream_or);
  }
  dispatcher_.clearDeferredDeleteList();
  parent_info.reset();

  EXPECT_EQ(200, info_handle.streamInfo().responseCode());
  EXPECT_TRUE(info_handle.streamInfo().requestComplete().has_value());
  EXPECT_FALSE(info_handle.streamInfo().parentStreamInfo().has_value());
  ASSERT_NE(nullptr, info_handle.streamInfo().getRequestHeaders());
  EXPECT_EQ("/snapshot", info_handle.streamInfo().getRequestHeaders()->getPathValue());
}

TEST_F(HttpClientAsyncClientImplTest, ReceiveSideWatermarksOnRealStream) {
  // Receive-side watermarks call readDisable(true)/(false) on the real upstream stream when
  // async_client_downstream_flow_control2 is enabled.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.async_client_downstream_flow_control2", "true"}});

  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, true));

  Envoy::Http::AsyncClient::StreamOptions options;
  options.setBufferLimit(16);
  auto stream_or = start(*client_, options);
  ASSERT_OK(stream_or);
  EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/stream")));

  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/false);

  EXPECT_CALL(upstreamStream(), readDisable(true));
  Buffer::OwnedImpl chunk1(std::string(20, 'a'));
  response_decoder_->decodeData(chunk1, /*end_stream=*/false);

  EXPECT_CALL(upstreamStream(), readDisable(false));
  std::optional<ResponseDataReader> data_reader;
  auto read_one = [](ResponseHeadersReader reader,
                     std::optional<ResponseDataReader>& out) -> Task<absl::Status> {
    ASSIGN_OR_CO_RETURN(auto hdrs, co_await std::move(reader).getHeaders());
    ASSIGN_OR_CO_RETURN(auto c, co_await hdrs.reader.getData());
    EXPECT_NE(c, nullptr);
    if (c != nullptr) {
      EXPECT_EQ(20, c->length());
    }
    out.emplace(std::move(hdrs.reader));
    co_return absl::OkStatus();
  };
  auto rh = launch(
      read_one(std::move(stream_or->reader), data_reader), executor_,
      [](absl::Status s) { EXPECT_OK(s); }, StartMode::Inline);
  ASSERT_TRUE(data_reader.has_value());

  Buffer::OwnedImpl empty;
  response_decoder_->decodeData(empty, /*end_stream=*/true);
  dispatcher_.clearDeferredDeleteList();
}

TEST_F(HttpClientAsyncClientImplTest, GetFullResponseOverflowResetsRealStreamInsideOnData) {
  // getFullResponse() overflow resets the real AsyncStreamImpl from inside onData().
  expectPoolReady();
  EXPECT_CALL(stream_encoder_, encodeHeaders(_, true));

  auto stream_or = start(*client_, Envoy::Http::AsyncClient::StreamOptions());
  ASSERT_OK(stream_or);
  EXPECT_OK(std::move(stream_or->sender).sendFinalHeaders(makeRequestHeaders("/overflow")));

  std::optional<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> result;
  auto reader_handle = launch(
      std::move(stream_or->reader).getFullResponse(/*max_body_size=*/10), executor_,
      [&](absl::StatusOr<Envoy::Http::ResponseMessagePtr> r) { result = std::move(r); },
      StartMode::Inline);

  ASSERT_NE(response_decoder_, nullptr);
  response_decoder_->decodeHeaders(makeResponseHeaders("200"), /*end_stream=*/false);

  EXPECT_CALL(upstreamStream(), resetStream(Envoy::Http::StreamResetReason::LocalReset));
  Buffer::OwnedImpl too_big(std::string(20, 'x'));
  response_decoder_->decodeData(too_big, /*end_stream=*/false);

  ASSERT_TRUE(result.has_value());
  EXPECT_THAT(*result, HasStatusCode(absl::StatusCode::kResourceExhausted));
  dispatcher_.clearDeferredDeleteList();
}

} // namespace
} // namespace Http
} // namespace Coroutine
} // namespace Envoy
