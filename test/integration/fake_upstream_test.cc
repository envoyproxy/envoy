#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/grpc/codec.h"
#include "source/common/grpc/common.h"

#include "test/integration/fake_upstream.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/proto/helloworld.pb.h"
#include "test/test_common/environment.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using std::chrono::milliseconds;
using testing::HasSubstr;
using testing::NiceMock;

constexpr milliseconds kShortTimeout{250};

std::string serializeGrpcFrame(const helloworld::HelloRequest& message) {
  return Grpc::Common::serializeToGrpcFrame(message)->toString();
}

helloworld::HelloRequest makeRequest(absl::string_view name) {
  helloworld::HelloRequest request;
  request.set_name(std::string(name));
  return request;
}

// Delivers chunks from a background thread, releasing one chunk per client dispatcher poll.
// waitForWithDispatcherRun only polls after body_ is drained, so each chunk is decoded in a
// separate wait cycle without sleeping.
class AsyncChunkFeeder {
public:
  AsyncChunkFeeder(Api::Api& api, NiceMock<Event::MockDispatcher>& dispatcher, FakeStream& stream,
                   std::vector<std::string> chunks)
      : dispatcher_(dispatcher), stream_(stream), chunks_(std::move(chunks)) {
    ON_CALL(dispatcher_, run(Event::Dispatcher::RunType::NonBlock))
        .WillByDefault([this](Event::Dispatcher::RunType) {
          absl::MutexLock lock(mutex_);
          ++ticks_;
        });
    thread_ = api.threadFactory().createThread([this]() {
      for (size_t i = 0; i < chunks_.size(); ++i) {
        {
          absl::MutexLock lock(mutex_);
          auto ready = [this, i]()
                           ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) { return stop_ || ticks_ > i; };
          mutex_.Await(absl::Condition(&ready));
          if (stop_) {
            return;
          }
        }
        Buffer::OwnedImpl buffer(chunks_[i]);
        stream_.decodeData(buffer, false);
      }
    });
  }

  ~AsyncChunkFeeder() {
    {
      absl::MutexLock lock(mutex_);
      stop_ = true;
    }
    thread_->join();
    ON_CALL(dispatcher_, run(Event::Dispatcher::RunType::NonBlock))
        .WillByDefault([](Event::Dispatcher::RunType) {});
  }

private:
  NiceMock<Event::MockDispatcher>& dispatcher_;
  FakeStream& stream_;
  const std::vector<std::string> chunks_;
  absl::Mutex mutex_;
  size_t ticks_ ABSL_GUARDED_BY(mutex_){0};
  bool stop_ ABSL_GUARDED_BY(mutex_){false};
  Thread::ThreadPtr thread_;
};

class FakeStreamGrpcTest : public testing::Test {
protected:
  FakeStreamGrpcTest()
      : api_(Api::createApiForTest(time_system_)), upstream_config_(time_system_),
        upstream_(0, TestEnvironment::getIpVersionsForTest().front(), upstream_config_,
                  /*defer_initialization=*/true),
        shared_connection_(connection_),
        http_connection_(upstream_, shared_connection_, Http::CodecType::HTTP1, time_system_,
                         upstream_config_.max_request_headers_kb_,
                         upstream_config_.max_request_headers_count_,
                         upstream_config_.headers_with_underscores_action_),
        stream_(http_connection_, encoder_, time_system_) {
    http_connection_.initialize();
  }

  void feedSync(absl::string_view data) {
    Buffer::OwnedImpl buffer(data);
    stream_.decodeData(buffer, false);
  }

  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  FakeUpstreamConfig upstream_config_;
  FakeUpstream upstream_;
  NiceMock<Network::MockServerConnection> connection_;
  SharedConnectionWrapper shared_connection_;
  FakeHttpConnection http_connection_;
  NiceMock<Http::MockResponseEncoder> encoder_;
  NiceMock<Event::MockDispatcher> client_dispatcher_;
  FakeStream stream_;
};

TEST_F(FakeStreamGrpcTest, CoalescedFrameWithPartialHeaderLessThanFiveBytes) {
  const std::string frame1 = serializeGrpcFrame(makeRequest("first"));
  const std::string frame2 = serializeGrpcFrame(makeRequest("a"));
  ASSERT_EQ(frame2.size(), 8);

  // Coalesce frame 1 with the first 4 bytes of frame 2's header, leaving 4 bytes (< 5).
  feedSync(frame1 + frame2.substr(0, 4));

  helloworld::HelloRequest received1;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received1, kShortTimeout));
  EXPECT_EQ(received1.name(), "first");

  feedSync(frame2.substr(4));
  helloworld::HelloRequest received2;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received2, kShortTimeout));
  EXPECT_EQ(received2.name(), "a");
}

TEST_F(FakeStreamGrpcTest, CoalescedFrameWithExactFiveHeaderBytes) {
  const std::string frame1 = serializeGrpcFrame(makeRequest("first"));
  const std::string frame2 = serializeGrpcFrame(makeRequest("a"));
  ASSERT_EQ(frame2.size(), 8);

  // Coalesce frame 1 with frame 2's full 5-byte header, leaving 3 payload bytes (< 5).
  feedSync(frame1 + frame2.substr(0, 5));

  helloworld::HelloRequest received1;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received1, kShortTimeout));
  EXPECT_EQ(received1.name(), "first");

  feedSync(frame2.substr(5));
  helloworld::HelloRequest received2;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received2, kShortTimeout));
  EXPECT_EQ(received2.name(), "a");
}

TEST_F(FakeStreamGrpcTest, CoalescedFrameWithPartialPayloadLessThanFiveBytesRemaining) {
  const std::string frame1 = serializeGrpcFrame(makeRequest("first"));
  const std::string frame2 = serializeGrpcFrame(makeRequest("hello"));
  ASSERT_EQ(frame2.size(), 12);

  // Leave only 2 payload bytes remaining for frame 2.
  feedSync(frame1 + frame2.substr(0, 10));

  helloworld::HelloRequest received1;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received1, kShortTimeout));
  EXPECT_EQ(received1.name(), "first");

  feedSync(frame2.substr(10));
  helloworld::HelloRequest received2;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received2, kShortTimeout));
  EXPECT_EQ(received2.name(), "hello");
}

TEST_F(FakeStreamGrpcTest, CoalescedFrameWithPartialPayloadAtLeastFiveBytesRemaining) {
  const std::string frame1 = serializeGrpcFrame(makeRequest("first"));
  const std::string frame2 = serializeGrpcFrame(makeRequest("12345678"));
  ASSERT_EQ(frame2.size(), 15);

  // Coalesce frame 1 with 5-byte header + 2 payload bytes of frame 2, leaving 8 bytes.
  feedSync(frame1 + frame2.substr(0, 7));

  helloworld::HelloRequest received1;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received1, kShortTimeout));
  EXPECT_EQ(received1.name(), "first");

  // Deliver the remaining 8 bytes as 5 + 3. Calculating length() - last_body_size (10 - 5 = 5)
  // over-waits when only 3 bytes remain.
  AsyncChunkFeeder feeder(*api_, client_dispatcher_, stream_,
                          {frame2.substr(7, 5), frame2.substr(12, 3)});
  helloworld::HelloRequest received2;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received2, kShortTimeout));
  EXPECT_EQ(received2.name(), "12345678");
}

TEST_F(FakeStreamGrpcTest, SingleFrameFirstChunkLargerThanPayloadLength) {
  const std::string frame = serializeGrpcFrame(makeRequest("abcd"));
  ASSERT_EQ(frame.size(), 11); // 5-byte header + 6-byte payload.

  // First chunk is 10 bytes (> payload length 6), leaving 1 byte. Subtracting last_body_size from
  // uint32_t grpc_decoder_.length() causes unsigned underflow and over-waits.
  feedSync(frame.substr(0, 10));
  AsyncChunkFeeder feeder(*api_, client_dispatcher_, stream_, {frame.substr(10, 1)});

  helloworld::HelloRequest received;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
  EXPECT_EQ(received.name(), "abcd");
}

TEST_F(FakeStreamGrpcTest, SingleFrameAcrossThreeAsyncChunks) {
  const std::string payload_name(28, 'x');
  const std::string frame = serializeGrpcFrame(makeRequest(payload_name));
  ASSERT_EQ(frame.size(), 35); // 5-byte header + 30-byte payload.

  // First chunk is 10 bytes (header + 5 payload). A 20-byte second chunk would wake an early
  // waitForData(30 - 10) while 5 payload bytes still remain in the third chunk.
  AsyncChunkFeeder feeder(*api_, client_dispatcher_, stream_,
                          {frame.substr(0, 10), frame.substr(10, 20), frame.substr(30, 5)});

  helloworld::HelloRequest received;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
  EXPECT_EQ(received.name(), payload_name);
}

TEST_F(FakeStreamGrpcTest, SingleFrameOneByteAtATime) {
  const std::string frame = serializeGrpcFrame(makeRequest("hi"));
  ASSERT_EQ(frame.size(), 9);

  std::vector<std::string> chunks;
  chunks.reserve(frame.size());
  for (size_t i = 0; i < frame.size(); ++i) {
    chunks.push_back(frame.substr(i, 1));
  }

  AsyncChunkFeeder feeder(*api_, client_dispatcher_, stream_, std::move(chunks));
  helloworld::HelloRequest received;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
  EXPECT_EQ(received.name(), "hi");
}

TEST_F(FakeStreamGrpcTest, ZeroLengthFrames) {
  const std::string empty_frame(Grpc::GRPC_FRAME_HEADER_SIZE, '\0');

  // Pre-buffered zero-length frame.
  feedSync(empty_frame);
  helloworld::HelloRequest received;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, milliseconds(0)));
  EXPECT_TRUE(received.name().empty());

  // Zero-length frame split across 3 async chunks.
  {
    AsyncChunkFeeder feeder(
        *api_, client_dispatcher_, stream_,
        {empty_frame.substr(0, 2), empty_frame.substr(2, 2), empty_frame.substr(4, 1)});
    ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
  }

  // Zero-length frame coalesced behind a non-empty frame (3 bytes + 2 bytes).
  const std::string frame1 = serializeGrpcFrame(makeRequest("one"));
  feedSync(frame1 + empty_frame.substr(0, 3));
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
  EXPECT_EQ(received.name(), "one");

  feedSync(empty_frame.substr(3, 2));
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout));
}

TEST_F(FakeStreamGrpcTest, InvalidFrameFlagFailsImmediately) {
  // Single invalid flag byte should fail decoding instead of waiting for 5 header bytes.
  const std::string invalid_flag(1, static_cast<char>(Grpc::CONNECT_FH_EOS));
  feedSync(invalid_flag);

  helloworld::HelloRequest received;
  const testing::AssertionResult result =
      stream_.waitForGrpcMessage(client_dispatcher_, received, kShortTimeout);
  EXPECT_FALSE(result);
  EXPECT_THAT(result.message(), HasSubstr("Couldn't decode gRPC data frame"));
}

TEST_F(FakeStreamGrpcTest, ValidFrameFollowedByInvalidFrameFlagFails) {
  const std::string frame1 = serializeGrpcFrame(makeRequest("ok"));
  feedSync(frame1);

  helloworld::HelloRequest received1;
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received1, kShortTimeout));
  EXPECT_EQ(received1.name(), "ok");

  std::string invalid_frame(Grpc::GRPC_FRAME_HEADER_SIZE, '\0');
  invalid_frame[0] = static_cast<char>(Grpc::CONNECT_FH_EOS);
  feedSync(invalid_frame);

  helloworld::HelloRequest received2;
  const testing::AssertionResult result =
      stream_.waitForGrpcMessage(client_dispatcher_, received2, kShortTimeout);
  EXPECT_FALSE(result);
  EXPECT_THAT(result.message(), HasSubstr("Couldn't decode gRPC data frame"));
}

TEST_F(FakeStreamGrpcTest, TimeoutsAndZeroTimeoutWithBufferedData) {
  helloworld::HelloRequest received;

  const testing::AssertionResult empty_timeout =
      stream_.waitForGrpcMessage(client_dispatcher_, received, milliseconds(20));
  EXPECT_FALSE(empty_timeout);
  EXPECT_THAT(empty_timeout.message(), HasSubstr("Timed out waiting for start of gRPC message."));

  // Already-buffered complete frame succeeds even with a 0ms timeout.
  feedSync(serializeGrpcFrame(makeRequest("ready")));
  ASSERT_TRUE(stream_.waitForGrpcMessage(client_dispatcher_, received, milliseconds(0)));
  EXPECT_EQ(received.name(), "ready");

  // Partial frame times out waiting for the end of the message.
  const std::string frame = serializeGrpcFrame(makeRequest("partial"));
  feedSync(frame.substr(0, 6));
  const testing::AssertionResult partial_timeout =
      stream_.waitForGrpcMessage(client_dispatcher_, received, milliseconds(20));
  EXPECT_FALSE(partial_timeout);
  EXPECT_THAT(partial_timeout.message(), HasSubstr("Timed out waiting for end of gRPC message."));
}

} // namespace
} // namespace Envoy
