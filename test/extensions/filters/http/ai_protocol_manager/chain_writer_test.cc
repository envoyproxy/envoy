#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/dispatcher_executor.h"
#include "source/common/coroutine/launch.h"
#include "source/extensions/filters/http/ai_protocol_manager/chain_writer.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"
#include "source/extensions/filters/http/ai_protocol_manager/stream_payload.h"

#include "test/extensions/filters/http/ai_protocol_manager/fake_bridge.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

using ::Envoy::StatusHelpers::HasStatusCode;
using ::Envoy::StatusHelpers::IsOk;

class ChainWriterTest : public testing::Test {
protected:
  ChainWriterTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test")),
        bridge_(*dispatcher_), writer_(bridge_),
        executor_(std::make_shared<Coroutine::DispatcherExecutor>(*dispatcher_)) {}

  // Runs until no posted, current-iteration, or next-iteration callbacks remain queued (returning
  // immediately once work completes or parks on a watermark).
  void drain() { dispatcher_->run(Event::Dispatcher::RunType::Block); }

  PayloadReaderSharedPtr store(absl::string_view bytes) {
    InMemoryExternalBufferFactory factory;
    std::shared_ptr<ExternalBuffer> ext = factory.createBuffer(*dispatcher_);
    ext->write(std::make_unique<Buffer::OwnedImpl>(bytes), /*end_stream=*/true,
               [](ExternalBufferStatus) {});
    drain();
    return PayloadReader::fromExternalBuffer(std::move(ext));
  }

  Coroutine::Task<absl::Status> stream(PayloadReader& reader, uint64_t offset, uint64_t length) {
    co_return co_await streamPayload(reader, offset, length, writer_);
  }

  Coroutine::Task<absl::Status> inject(Buffer::Instance& data) {
    co_return co_await writer_.inject(data);
  }

  Coroutine::DetachedHandle launch(Coroutine::Task<absl::Status> task) {
    return Coroutine::launch(
        std::move(task), executor_, [this](absl::Status status) { result_ = std::move(status); },
        Coroutine::StartMode::Inline);
  }

  std::string injected() { return bridge_.injected_.toString(); }

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  // Declared before writer_ so it outlives the objects that reference it.
  FakeBridge bridge_;
  ChainWriter writer_;
  std::shared_ptr<Coroutine::DispatcherExecutor> executor_;
  absl::Status result_ = absl::UnknownError("never completed");
};

TEST_F(ChainWriterTest, StreamsARangeOfTheReader) {
  PayloadReaderSharedPtr reader = store("0123456789");
  Coroutine::DetachedHandle handle = launch(stream(*reader, 2, 4));
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "2345");
}

// Streaming a payload spanning > ChainWriter::WriteChunkSize and exceeding the 8-chunk
// per-iteration injection budget yields across event-loop iterations and delivers every byte.
TEST_F(ChainWriterTest, StreamsMultiChunkPayloadExceedingInjectionBudget) {
  std::string payload;
  payload.reserve(10 * ChainWriter::WriteChunkSize + 123);
  for (size_t i = 0; i < 10; ++i) {
    payload.append(ChainWriter::WriteChunkSize, static_cast<char>('a' + i));
  }
  payload.append(123, 'z');

  PayloadReaderSharedPtr reader = store(payload);
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, payload.size()));
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), payload);
  EXPECT_EQ(bridge_.inject_calls_, 11);
}

// Raising the write high watermark mid-stream pauses streamPayload() until the watermark drops,
// then resumes and injects the remaining chunks in order.
TEST_F(ChainWriterTest, StreamsWithWatermarkPauseAndResumeMidStream) {
  const std::string payload = std::string(ChainWriter::WriteChunkSize, 'a') +
                              std::string(ChainWriter::WriteChunkSize, 'b') +
                              std::string(ChainWriter::WriteChunkSize, 'c');
  PayloadReaderSharedPtr reader = store(payload);

  bridge_.on_inject_ = [this]() {
    if (bridge_.inject_calls_ == 1) {
      bridge_.raiseWriteWatermark();
    }
  };
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, payload.size()));
  drain();

  EXPECT_EQ(bridge_.inject_calls_, 1);
  EXPECT_EQ(injected(), std::string(ChainWriter::WriteChunkSize, 'a'));
  EXPECT_EQ(result_.code(), absl::StatusCode::kUnknown);

  bridge_.lowerWriteWatermark();
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(bridge_.inject_calls_, 3);
  EXPECT_EQ(injected(), payload);
}

// Per ExternalBuffer's exact-length contract, a short chunk returned by an ExternalBuffer is
// rejected by PayloadReader and propagated as DataLossError by streamPayload().
TEST_F(ChainWriterTest, ShortExternalChunkReturnsDataLoss) {
  class ShortChunkExternalBuffer : public ExternalBuffer {
  public:
    void write(Buffer::InstancePtr, bool, WriteCallback done) override {
      done(ExternalBufferStatus::Ok);
    }
    void read(uint64_t, uint64_t, ReadCallback done) override {
      done(ExternalBufferStatus::Ok, std::make_unique<Buffer::OwnedImpl>("01"));
    }
    uint64_t length() const override { return 4; }
  };

  PayloadReaderSharedPtr reader =
      PayloadReader::fromExternalBuffer(std::make_shared<ShortChunkExternalBuffer>());
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, 4));
  drain();

  EXPECT_THAT(result_, HasStatusCode(absl::StatusCode::kDataLoss));
  EXPECT_TRUE(reader->hasFailed());
  EXPECT_EQ(injected(), "");
}

// Streaming from a pending external reader suspends until completeExternalHandoff() makes the
// backing ExternalBuffer available, then injects the requested range.
TEST_F(ChainWriterTest, StreamsFromPendingExternalReaderAfterHandoff) {
  PayloadReaderSharedPtr reader = PayloadReader::createPendingExternal(10);
  Coroutine::DetachedHandle handle = launch(stream(*reader, 2, 6));
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kUnknown);
  EXPECT_EQ(injected(), "");

  InMemoryExternalBufferFactory factory;
  std::shared_ptr<ExternalBuffer> ext = factory.createBuffer(*dispatcher_);
  ext->write(std::make_unique<Buffer::OwnedImpl>("0123456789"), /*end_stream=*/true,
             [](ExternalBufferStatus) {});
  drain();

  reader->completeExternalHandoff(std::move(ext));
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "234567");
}

TEST_F(ChainWriterTest, EmptyRangeCompletesWithoutSuspending) {
  Buffer::OwnedImpl empty;
  PayloadReaderSharedPtr reader = PayloadReader::fromInMemory(empty);
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, 0));

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, OutOfBoundsStreamReturnsInvalidArgument) {
  PayloadReaderSharedPtr reader = store("hello");
  Coroutine::DetachedHandle handle = launch(stream(*reader, 3, 5));
  drain();

  EXPECT_THAT(result_, HasStatusCode(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, PendingExternalHandoffFailureReturnsDataLoss) {
  PayloadReaderSharedPtr reader = PayloadReader::createPendingExternal(4);
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, 4));
  reader->failExternalHandoff();
  drain();

  EXPECT_THAT(result_, HasStatusCode(absl::StatusCode::kDataLoss));
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, FailedZeroLengthReaderReturnsDataLoss) {
  PayloadReaderSharedPtr reader = PayloadReader::createFailed(0);
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, 0));

  EXPECT_THAT(result_, HasStatusCode(absl::StatusCode::kDataLoss));
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, CancelStopsAPendingRangeStream) {
  PayloadReaderSharedPtr reader = store("0123456789");
  Coroutine::DetachedHandle handle = launch(stream(*reader, 0, 10));
  handle.cancel();
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, InjectsTheCallersBytesAndDrainsThem) {
  Buffer::OwnedImpl data;
  data.add("hello");
  Coroutine::DetachedHandle handle = launch(inject(data));
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "hello");
  EXPECT_EQ(data.length(), 0) << "the caller's buffer was not drained";
}

// Nothing to write means nothing to wait for: the await resolves on the caller's stack, without a
// trip through the dispatcher. Asserting before drain() is what makes that visible.
TEST_F(ChainWriterTest, EmptyInjectCompletesWithoutSuspending) {
  Buffer::OwnedImpl data;
  Coroutine::DetachedHandle handle = launch(inject(data));

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, CancelStopsAPendingInject) {
  Buffer::OwnedImpl data;
  data.add("hello");
  Coroutine::DetachedHandle handle = launch(inject(data));
  handle.cancel();
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(injected(), "");
}

TEST_F(ChainWriterTest, CoroutineInjectPausesOnWatermarkAndResumesWhenDrained) {
  bridge_.raiseWriteWatermark();

  Buffer::OwnedImpl data;
  data.add("paused-payload");
  Coroutine::DetachedHandle handle = launch(inject(data));
  drain();

  EXPECT_EQ(injected(), "");
  EXPECT_EQ(result_.code(), absl::StatusCode::kUnknown);

  bridge_.lowerWriteWatermark();
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "paused-payload");
}

// If the watermark rises again before the scheduled write-resume callback runs, the writer re-arms
// rather than injecting into a paused chain.
TEST_F(ChainWriterTest, RearmsWhenWatermarkRisesBeforeScheduledResumeRuns) {
  bridge_.raiseWriteWatermark();

  Buffer::OwnedImpl data;
  data.add("rearmed-payload");
  Coroutine::DetachedHandle handle = launch(inject(data));
  drain();
  EXPECT_EQ(injected(), "");

  // Lower schedules the resume callback for current iteration; raising again before the loop runs
  // exercises the re-arm branch.
  bridge_.lowerWriteWatermark();
  bridge_.raiseWriteWatermark();
  drain();
  EXPECT_EQ(injected(), "");
  EXPECT_EQ(result_.code(), absl::StatusCode::kUnknown);

  bridge_.lowerWriteWatermark();
  drain();
  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(injected(), "rearmed-payload");
}

// Cancelling the coroutine's DetachedHandle while parked on write back-pressure disarms the bridge
// write-resume callback via LeafAwaitable::onCancel() and unwinds the coroutine synchronously.
TEST_F(ChainWriterTest, CancelUnwindsParkedWatermarkCoroutineInject) {
  bridge_.raiseWriteWatermark();

  Buffer::OwnedImpl data;
  data.add("0123456789");
  Coroutine::DetachedHandle handle = launch(inject(data));
  drain();
  EXPECT_EQ(injected(), "");

  handle.cancel();
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(injected(), "");
}

// Cancelling while parked on an exhausted per-iteration injection budget disarms budget_cb_
// cleanly.
TEST_F(ChainWriterTest, CancelUnwindsBudgetYieldedInject) {
  Buffer::OwnedImpl data(std::string(10 * ChainWriter::WriteChunkSize, 'x'));
  std::optional<Coroutine::DetachedHandle> handle;
  bridge_.on_inject_ = [&]() {
    if (bridge_.inject_calls_ == 8) {
      // Current-iteration post runs after chunk 9 parks on budget_cb_ (next iteration) and before
      // the next loop iteration executes.
      dispatcher_->post([&]() {
        if (handle.has_value()) {
          handle->cancel();
        }
      });
    }
  };
  handle = launch(inject(data));
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(bridge_.inject_calls_, 8);
}

// If the write watermark rises while parked on a next-iteration budget yield, inject() pauses on
// FilterChainWritable rather than emitting the next chunk into a write-paused chain.
TEST_F(ChainWriterTest, PausesWhenWatermarkRisesDuringBudgetYield) {
  Buffer::OwnedImpl data(std::string(9 * ChainWriter::WriteChunkSize, 'w'));
  bridge_.on_inject_ = [&]() {
    if (bridge_.inject_calls_ == 8) {
      // Current-iteration post runs after chunk 9 parks on budget_cb_ (next iteration) and before
      // budget_cb_ executes in the next loop iteration.
      dispatcher_->post([&]() { bridge_.raiseWriteWatermark(); });
    }
  };
  Coroutine::DetachedHandle handle = launch(inject(data));
  drain();

  EXPECT_EQ(bridge_.inject_calls_, 8);
  EXPECT_EQ(result_.code(), absl::StatusCode::kUnknown);

  bridge_.lowerWriteWatermark();
  drain();

  EXPECT_THAT(result_, IsOk());
  EXPECT_EQ(bridge_.inject_calls_, 9);
}

// Re-entrant cancellation inside bridge_.injectData() resolves InjectChunk with CancelledError
// without emitting further chunks.
TEST_F(ChainWriterTest, ReentrantCancelDuringInjectStopsImmediately) {
  Buffer::OwnedImpl data(std::string(3 * ChainWriter::WriteChunkSize, 'z'));
  std::optional<Coroutine::DetachedHandle> handle;
  bridge_.on_inject_ = [&]() {
    if (handle.has_value()) {
      handle->cancel();
    }
  };
  handle = launch(inject(data));
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(bridge_.inject_calls_, 1);
}

// Even when on-stack cancellation occurs during the final (or only) chunk of inject(), InjectChunk
// surfaces CancelledError rather than returning OkStatus().
TEST_F(ChainWriterTest, ReentrantCancelOnFinalChunkReturnsCancelled) {
  Buffer::OwnedImpl data("single-chunk");
  std::optional<Coroutine::DetachedHandle> handle;
  bridge_.on_inject_ = [&]() {
    if (handle.has_value()) {
      handle->cancel();
    }
  };
  handle = launch(inject(data));
  drain();

  EXPECT_EQ(result_.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(bridge_.inject_calls_, 1);
}

TEST_F(ChainWriterTest, ReusesSchedulableCallbackAcrossBudgetYieldsAndWatermarkPauses) {
  struct FakeSchedulableCallback : public Event::SchedulableCallback {
    FakeSchedulableCallback(std::deque<Event::PostCb>& q, std::function<void()> cb)
        : queue(q), callback(std::move(cb)) {}
    void scheduleCallbackCurrentIteration() override { enqueue(); }
    void scheduleCallbackNextIteration() override { enqueue(); }
    void cancel() override { is_enabled = false; }
    bool enabled() override { return is_enabled; }
    void enqueue() {
      if (is_enabled) {
        return;
      }
      is_enabled = true;
      queue.push_back([this]() {
        if (is_enabled) {
          is_enabled = false;
          callback();
        }
      });
    }
    std::deque<Event::PostCb>& queue;
    std::function<void()> callback;
    bool is_enabled{false};
  };

  NiceMock<Event::MockDispatcher> mock_dispatcher;
  uint32_t created_schedulable_cbs = 0;
  std::deque<Event::PostCb> posted;
  ON_CALL(mock_dispatcher, post(testing::_)).WillByDefault([&posted](Event::PostCb cb) {
    posted.push_back(std::move(cb));
  });
  ON_CALL(mock_dispatcher, createSchedulableCallback_(testing::_))
      .WillByDefault([&](std::function<void()> cb) -> Event::SchedulableCallback* {
        ++created_schedulable_cbs;
        return new FakeSchedulableCallback(posted, std::move(cb));
      });

  FakeBridge mock_bridge(mock_dispatcher);
  ChainWriter writer(mock_bridge);
  auto executor = std::make_shared<Coroutine::DispatcherExecutor>(mock_dispatcher);

  // 20 chunks (> 2 * InjectChunksPerIteration) + watermark pause/resume across two inject() calls
  // must allocate at most two SchedulableCallbacks (one for write_resume_cb_, one for budget_cb_)
  // for the writer's lifetime.
  const std::string part1(20 * ChainWriter::WriteChunkSize, 'a');
  const std::string part2(10 * ChainWriter::WriteChunkSize, 'b');
  mock_bridge.raiseWriteWatermark();

  absl::Status status = absl::UnknownError("pending");
  auto run_two_injects = [](ChainWriter& w, std::string p1,
                            std::string p2) -> Coroutine::Task<absl::Status> {
    Buffer::OwnedImpl b1(p1);
    if (absl::Status s = co_await w.inject(b1); !s.ok()) {
      co_return s;
    }
    Buffer::OwnedImpl b2(p2);
    co_return co_await w.inject(b2);
  };
  Coroutine::DetachedHandle h = Coroutine::launch(
      run_two_injects(writer, part1, part2), executor,
      [&status](absl::Status s) { status = std::move(s); }, Coroutine::StartMode::Inline);

  while (!posted.empty()) {
    Event::PostCb cb = std::move(posted.front());
    posted.pop_front();
    cb();
  }
  EXPECT_EQ(mock_bridge.injected_.length(), 0);

  mock_bridge.lowerWriteWatermark();
  while (!posted.empty()) {
    Event::PostCb cb = std::move(posted.front());
    posted.pop_front();
    cb();
  }

  EXPECT_THAT(status, IsOk());
  EXPECT_EQ(mock_bridge.injected_.toString(), part1 + part2);
  EXPECT_EQ(created_schedulable_cbs, 2);
}

// Once a bridge is detached or has reported an unrecoverable error, ChainWriter::inject() stops
// emitting and returns CancelledError whether the error occurs before inject(), during yield(),
// mid-chunk, or while waiting on a watermark or budget callback.
TEST_F(ChainWriterTest, InjectReturnsCancelledWhenBridgeDetachedOrFailed) {
  // 1) Already detached before inject().
  {
    FakeBridge detached_bridge(*dispatcher_);
    ChainWriter writer(detached_bridge);
    detached_bridge.detachFromFilterChain();
    absl::Status status = absl::UnknownError("pending");
    Buffer::OwnedImpl data("hello");
    Coroutine::DetachedHandle handle = Coroutine::launch(
        writer.inject(data), executor_, [&status](absl::Status s) { status = std::move(s); },
        Coroutine::StartMode::Inline);
    drain();
    EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
    EXPECT_EQ(detached_bridge.inject_calls_, 0);
  }

  // 2) Unrecoverable error fires while inject() is suspended in Coroutine::yield().
  {
    FakeBridge failing_bridge(*dispatcher_);
    ChainWriter writer(failing_bridge);
    absl::Status status = absl::UnknownError("pending");
    Buffer::OwnedImpl data("hello");
    Coroutine::DetachedHandle handle = Coroutine::launch(
        writer.inject(data), executor_, [&status](absl::Status s) { status = std::move(s); },
        Coroutine::StartMode::Inline);
    failing_bridge.notifyUnrecoverableError();
    drain();
    EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
    EXPECT_EQ(failing_bridge.inject_calls_, 0);
  }

  // 3) Unrecoverable error fires after the first chunk while more chunks remain.
  {
    FakeBridge mid_fail_bridge(*dispatcher_);
    ChainWriter writer(mid_fail_bridge);
    mid_fail_bridge.on_inject_ = [&mid_fail_bridge]() {
      mid_fail_bridge.notifyUnrecoverableError();
    };
    absl::Status status = absl::UnknownError("pending");
    Buffer::OwnedImpl data(std::string(2 * ChainWriter::WriteChunkSize, 'a'));
    Coroutine::DetachedHandle handle = Coroutine::launch(
        writer.inject(data), executor_, [&status](absl::Status s) { status = std::move(s); },
        Coroutine::StartMode::Inline);
    drain();
    EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
    EXPECT_EQ(mid_fail_bridge.inject_calls_, 1);
  }

  // 4) Bridge fails while suspended on next-iteration injection budget refill.
  {
    FakeBridge budget_fail_bridge(*dispatcher_);
    ChainWriter writer(budget_fail_bridge);
    absl::Status status = absl::UnknownError("pending");
    // 9 chunks exhaust the 8-chunk budget on the first iteration and schedule budget_cb_.
    budget_fail_bridge.on_inject_ = [&]() {
      if (budget_fail_bridge.inject_calls_ == 8) {
        dispatcher_->post([&budget_fail_bridge]() { budget_fail_bridge.detachFromFilterChain(); });
      }
    };
    Buffer::OwnedImpl data(std::string(9 * ChainWriter::WriteChunkSize, 'b'));
    Coroutine::DetachedHandle handle = Coroutine::launch(
        writer.inject(data), executor_, [&status](absl::Status s) { status = std::move(s); },
        Coroutine::StartMode::Inline);
    drain();
    EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
    EXPECT_EQ(budget_fail_bridge.inject_calls_, 8);
  }

  // 5) Bridge fails / detaches while parked on write high watermark in FilterChainWritable.
  {
    FakeBridge watermark_fail_bridge(*dispatcher_);
    ChainWriter writer(watermark_fail_bridge);
    watermark_fail_bridge.raiseWriteWatermark();
    absl::Status status = absl::UnknownError("pending");
    Buffer::OwnedImpl data("hello");
    Coroutine::DetachedHandle handle = Coroutine::launch(
        writer.inject(data), executor_, [&status](absl::Status s) { status = std::move(s); },
        Coroutine::StartMode::Inline);
    drain();
    EXPECT_EQ(status.code(), absl::StatusCode::kUnknown);
    EXPECT_EQ(watermark_fail_bridge.inject_calls_, 0);

    watermark_fail_bridge.notifyUnrecoverableError();
    drain();
    EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
    EXPECT_EQ(watermark_fail_bridge.inject_calls_, 0);
  }
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
