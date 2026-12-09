#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "source/common/stats/deferred_metric_deleter.h"
#include "source/common/stats/null_counter.h"
#include "source/common/stats/symbol_table.h"

#include "test/mocks/event/mocks.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;

namespace Envoy {
namespace Stats {
namespace {

class FakeMetric : public NullCounterImpl {
public:
  FakeMetric(SymbolTable& symbol_table, std::function<void()> on_destroy)
      : NullCounterImpl(symbol_table), on_destroy_(std::move(on_destroy)) {}
  ~FakeMetric() override {
    if (on_destroy_) {
      on_destroy_();
    }
  }

private:
  std::function<void()> on_destroy_;
};

class DeferredMetricDeleterTest : public testing::Test {
protected:
  DeferredMetricDeleterTest() {
    ON_CALL(dispatcher_, post(_)).WillByDefault([this](Event::PostCb cb) {
      posted_callbacks_.push_back(std::move(cb));
    });
    deleter_.initialize(dispatcher_);
  }

  Event::PostCb popPostedCallback() {
    EXPECT_FALSE(posted_callbacks_.empty());
    Event::PostCb cb = std::move(posted_callbacks_.front());
    posted_callbacks_.pop_front();
    return cb;
  }

  void enqueueCountedMetrics(size_t count) {
    for (size_t i = 0; i < count; ++i) {
      EXPECT_TRUE(
          deleter_.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
    }
  }

  SymbolTableImpl symbol_table_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  std::deque<Event::PostCb> posted_callbacks_;
  std::atomic<uint32_t> destroyed_{0};
  // Declared last so `~DeferredMetricDeleter()` drains before `symbol_table_` and `destroyed_`.
  DeferredMetricDeleter deleter_;
};

class DeferredMetricDeleterRealDispatcherTest : public testing::Test {
protected:
  DeferredMetricDeleterRealDispatcherTest() { deleter_.initialize(*main_dispatcher_); }

  SymbolTableImpl symbol_table_;
  Api::ApiPtr api_{Api::createApiForTest()};
  Event::DispatcherPtr main_dispatcher_{api_->allocateDispatcher("test_main")};
  std::atomic<uint32_t> destroyed_{0};
  // Declared last so `~DeferredMetricDeleter()` drains before `symbol_table_` and `destroyed_`.
  DeferredMetricDeleter deleter_;
};

TEST_F(DeferredMetricDeleterTest, InactiveBeforeInitializeAndAfterShutdown) {
  DeferredMetricDeleter deleter;
  EXPECT_FALSE(deleter.active());
  EXPECT_TRUE(deleter.empty());

  auto metric = std::make_unique<FakeMetric>(symbol_table_, [this]() { destroyed_.fetch_add(1); });
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_EQ(0, destroyed_.load());
  EXPECT_TRUE(deleter.empty());

  deleter.initialize(dispatcher_);
  EXPECT_TRUE(deleter.active());

  deleter.shutdown();
  EXPECT_FALSE(deleter.active());
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_EQ(0, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, CoalescesEnqueuesAndReArmsAfterDrain) {
  enqueueCountedMetrics(3);

  // Multiple enqueues coalesce into a single `post()`; none are deleted yet.
  ASSERT_EQ(1, posted_callbacks_.size());
  EXPECT_FALSE(deleter_.empty());
  EXPECT_EQ(0, destroyed_.load());

  popPostedCallback()();
  EXPECT_EQ(3, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
  EXPECT_TRUE(posted_callbacks_.empty());

  // Enqueueing again after draining posts a fresh callback.
  enqueueCountedMetrics(1);
  ASSERT_EQ(1, posted_callbacks_.size());
  popPostedCallback()();
  EXPECT_EQ(4, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, ChunkedDrainingAndShutdown) {
  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2 + 500;
  std::atomic<std::thread::id> destroyed_thread{};
  for (size_t i = 0; i < TotalMetrics; ++i) {
    EXPECT_TRUE(deleter_.enqueue(new FakeMetric(symbol_table_, [&]() {
      destroyed_thread.store(std::this_thread::get_id());
      destroyed_.fetch_add(1);
    })));
  }

  ASSERT_EQ(1, posted_callbacks_.size());
  EXPECT_EQ(0, destroyed_.load());

  // First tick deletes `MaxStatsToFlushPerEvent` (1,000) metrics as whole chunks
  // and schedules the continuation for the next event-loop iteration rather than posting.
  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  EXPECT_CALL(*next_drain_cb, scheduleCallbackNextIteration()).Times(2);
  Event::PostCb drain_cb = popPostedCallback();
  drain_cb();
  EXPECT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent, destroyed_.load());
  EXPECT_EQ(std::this_thread::get_id(), destroyed_thread.load());
  EXPECT_TRUE(posted_callbacks_.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Second tick runs the continuation callback, deletes another 1,000 metrics,
  // and schedules one more next-iteration continuation for the last 500.
  next_drain_cb->invokeCallback();
  EXPECT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2, destroyed_.load());
  EXPECT_TRUE(posted_callbacks_.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Enqueueing more metrics while yielding must not issue a same-iteration post().
  constexpr size_t ExtraMetrics = 100;
  enqueueCountedMetrics(ExtraMetrics);
  EXPECT_TRUE(posted_callbacks_.empty());

  // `shutdown()` cancels/destroys the continuation callback and synchronously
  // deletes all remaining 600 metrics.
  deleter_.shutdown();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());

  // Invoking a stale posted callback after `shutdown()` must be a safe no-op.
  drain_cb();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, FifoOrderingAcrossChunks) {
  std::vector<std::string> destroyed_names;
  auto enqueue_batch = [&](absl::string_view prefix, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      std::string label = absl::StrCat(prefix, i);
      EXPECT_TRUE(deleter_.enqueue(new FakeMetric(
          symbol_table_, [&, label = std::move(label)]() { destroyed_names.push_back(label); })));
    }
  };

  constexpr size_t Batch1Size = DeferredMetricDeleter::MaxStatsToFlushPerEvent + 500;
  enqueue_batch("batch1.", Batch1Size);
  ASSERT_EQ(1, posted_callbacks_.size());

  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);

  // Tick 1 deletes the oldest 1,000 entries (batch1.0 .. batch1.999).
  popPostedCallback()();
  ASSERT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent, destroyed_names.size());
  EXPECT_EQ("batch1.0", destroyed_names.front());
  EXPECT_EQ(absl::StrCat("batch1.", DeferredMetricDeleter::MaxStatsToFlushPerEvent - 1),
            destroyed_names.back());

  // Enqueue 1,200 newer metrics (> `MaxStatsToFlushPerEvent`) while 500 batch1 metrics remain.
  constexpr size_t Batch2Size = DeferredMetricDeleter::MaxStatsToFlushPerEvent + 200;
  enqueue_batch("batch2.", Batch2Size);

  // Tick 2 drains the remaining 500 batch1 metrics first (FIFO) rather than
  // starving them behind batch2.
  next_drain_cb->invokeCallback();
  ASSERT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2, destroyed_names.size());
  EXPECT_EQ(absl::StrCat("batch1.", DeferredMetricDeleter::MaxStatsToFlushPerEvent),
            destroyed_names[DeferredMetricDeleter::MaxStatsToFlushPerEvent]);
  EXPECT_EQ(absl::StrCat("batch1.", Batch1Size - 1), destroyed_names[Batch1Size - 1]);
  EXPECT_EQ("batch2.0", destroyed_names[Batch1Size]);

  deleter_.shutdown();
  EXPECT_EQ(Batch1Size + Batch2Size, destroyed_names.size());
}

TEST_F(DeferredMetricDeleterTest, BeforeChunkCallbackRunsBeforeEachChunk) {
  // Records each chunk's size and how many metrics were deleted before it.
  std::vector<std::pair<size_t, size_t>> chunks;
  DeferredMetricDeleter deleter([&](const std::vector<Metric*>& chunk) {
    chunks.emplace_back(chunk.size(), destroyed_.load());
  });
  deleter.initialize(dispatcher_);

  // `MaxStatsToFlushPerEvent` + 2 metrics fill whole chunks, then 2 more.
  constexpr size_t ChunkSize = DeferredMetricDeleter::FlushChunkSize;
  constexpr size_t ChunksPerEvent = DeferredMetricDeleter::MaxStatsToFlushPerEvent / ChunkSize;
  for (size_t i = 0; i < DeferredMetricDeleter::MaxStatsToFlushPerEvent + 2; ++i) {
    EXPECT_TRUE(
        deleter.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
  }
  ASSERT_EQ(1, posted_callbacks_.size());
  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);

  // The first event deletes the whole chunks that fit in its budget, running
  // the callback before each chunk's deletions.
  std::vector<std::pair<size_t, size_t>> expected;
  for (size_t i = 0; i < ChunksPerEvent; ++i) {
    expected.emplace_back(ChunkSize, i * ChunkSize);
  }
  popPostedCallback()();
  EXPECT_EQ(expected, chunks);

  // The next event deletes the final, partial chunk.
  next_drain_cb->invokeCallback();
  expected.emplace_back(2, DeferredMetricDeleter::MaxStatsToFlushPerEvent);
  EXPECT_EQ(expected, chunks);

  // `shutdown()` deletes synchronously without invoking the callback.
  chunks.clear();
  EXPECT_TRUE(
      deleter.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
  deleter.shutdown();
  EXPECT_TRUE(chunks.empty());
  EXPECT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent + 3, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, ReinitializeInvalidatesStaleEpochCallback) {
  enqueueCountedMetrics(1);
  ASSERT_EQ(1, posted_callbacks_.size());
  Event::PostCb stale_epoch1_cb = popPostedCallback();

  deleter_.shutdown();
  EXPECT_EQ(1, destroyed_.load());

  // Re-initialize and enqueue a metric in epoch 2.
  deleter_.initialize(dispatcher_);
  enqueueCountedMetrics(1);
  ASSERT_EQ(1, posted_callbacks_.size());

  // Running the stale epoch 1 callback must not drain epoch 2's queue.
  stale_epoch1_cb();
  EXPECT_EQ(1, destroyed_.load());

  popPostedCallback()();
  EXPECT_EQ(2, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, SameIterationRefillSharesFlushBudget) {
  // A drain that leaves part of the per-iteration budget unused reopens the gate.
  // A refill drained before the next event-loop iteration deletes whole chunks
  // only while they fit in the rest of that budget; chunks are never split, and
  // the ones that do not fit wait, in FIFO order, for the next iteration.
  constexpr size_t ChunkSize = DeferredMetricDeleter::FlushChunkSize;
  // Leaves 1.5 chunks of budget: room for one more whole chunk, but not two.
  constexpr size_t FirstBatch = DeferredMetricDeleter::MaxStatsToFlushPerEvent - ChunkSize * 3 / 2;
  enqueueCountedMetrics(FirstBatch);
  ASSERT_EQ(1, posted_callbacks_.size());
  popPostedCallback()();
  EXPECT_EQ(FirstBatch, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());

  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  EXPECT_CALL(*next_drain_cb, scheduleCallbackNextIteration());
  enqueueCountedMetrics(2 * ChunkSize);
  ASSERT_EQ(1, posted_callbacks_.size());
  popPostedCallback()();
  EXPECT_EQ(FirstBatch + ChunkSize, destroyed_.load());
  EXPECT_FALSE(deleter_.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // The next iteration starts with a full budget and deletes the remaining metrics.
  next_drain_cb->invokeCallback();
  EXPECT_EQ(FirstBatch + 2 * ChunkSize, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, ExhaustedBudgetKeepsGateClosedUntilNextIteration) {
  // Deleting exactly `MaxStatsToFlushPerEvent` metrics empties the queue but uses
  // the whole budget, so metrics released before the next iteration must not post.
  enqueueCountedMetrics(DeferredMetricDeleter::MaxStatsToFlushPerEvent);
  ASSERT_EQ(1, posted_callbacks_.size());

  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  EXPECT_CALL(*next_drain_cb, scheduleCallbackNextIteration());
  popPostedCallback()();
  EXPECT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  enqueueCountedMetrics(5);
  EXPECT_TRUE(posted_callbacks_.empty());

  // The next iteration resets the budget, deletes the 5 metrics, and reopens the gate.
  next_drain_cb->invokeCallback();
  EXPECT_EQ(DeferredMetricDeleter::MaxStatsToFlushPerEvent + 5, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
  enqueueCountedMetrics(1);
  EXPECT_EQ(1, posted_callbacks_.size());
}

TEST_F(DeferredMetricDeleterTest, InlinePostDrainsReentrantEnqueues) {
  // With a dispatcher that runs `post()` callbacks inline, a metric enqueued
  // while a drain is deleting another one (here, from its destructor) is
  // deleted before the drain returns, without a continuation callback.
  NiceMock<Event::MockDispatcher> inline_dispatcher;
  EXPECT_CALL(inline_dispatcher, createSchedulableCallback_(_)).Times(0);
  DeferredMetricDeleter deleter;
  deleter.initialize(inline_dispatcher);

  EXPECT_TRUE(deleter.enqueue(new FakeMetric(symbol_table_, [&]() {
    destroyed_.fetch_add(1);
    EXPECT_TRUE(
        deleter.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
  })));
  EXPECT_EQ(2, destroyed_.load());
  EXPECT_TRUE(deleter.empty());
}

TEST_F(DeferredMetricDeleterTest, InlinePostChurnBeyondChunkSizeNeedsNoSchedulableCallback) {
  // The default `NiceMock<Event::MockDispatcher>` runs `post()` callbacks inline
  // and returns nullptr from `createSchedulableCallback()`. Each enqueue below
  // drains inline and empties the queue, so no continuation callback may be
  // requested no matter how many metrics are released over the deleter's lifetime.
  NiceMock<Event::MockDispatcher> inline_dispatcher;
  EXPECT_CALL(inline_dispatcher, createSchedulableCallback_(_)).Times(0);
  DeferredMetricDeleter deleter;
  deleter.initialize(inline_dispatcher);

  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2 + 1;
  for (size_t i = 0; i < TotalMetrics; ++i) {
    EXPECT_TRUE(
        deleter.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
    EXPECT_EQ(i + 1, destroyed_.load());
  }
  EXPECT_TRUE(deleter.empty());
}

TEST_F(DeferredMetricDeleterRealDispatcherTest, ChunkedDrainingYieldsToEventLoop) {
  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxStatsToFlushPerEvent * 3 + 500;
  for (size_t i = 0; i < TotalMetrics; ++i) {
    EXPECT_TRUE(
        deleter_.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
  }

  // Enable a 0ms timer during iteration 1's `post()` phase. Because continuation
  // chunks use `scheduleCallbackNextIteration()` rather than `post()`, the timer
  // must fire on iteration 2 (after at most 2 chunks) instead of being starved
  // until all 3,500 metrics are deleted in iteration 1.
  uint32_t destroyed_when_timer_fired = 0;
  bool timer_fired = false;
  Event::TimerPtr timer = main_dispatcher_->createTimer([&]() {
    timer_fired = true;
    destroyed_when_timer_fired = destroyed_.load();
  });
  main_dispatcher_->post([&]() { timer->enableTimer(std::chrono::milliseconds(0)); });

  main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_TRUE(timer_fired);
  EXPECT_LE(destroyed_when_timer_fired, DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2);
  EXPECT_EQ(TotalMetrics, destroyed_.load());
}

TEST_F(DeferredMetricDeleterRealDispatcherTest, SameIterationRefillsYieldToEventLoop) {
  constexpr size_t BatchSize = 10;
  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxStatsToFlushPerEvent * 2 + 500;
  size_t enqueued = 0;
  auto enqueue_batch = [&]() {
    const size_t count = std::min(BatchSize, TotalMetrics - enqueued);
    for (size_t i = 0; i < count; ++i) {
      EXPECT_TRUE(
          deleter_.enqueue(new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); })));
    }
    enqueued += count;
  };

  // Simulates stat releases that arrive as soon as the deleter catches up:
  // while the queue is empty, refill within the same event-loop iteration, and
  // once the deleter defers work, retry on the next iteration.
  Event::SchedulableCallbackPtr retry_cb;
  std::function<void()> refill = [&]() {
    if (enqueued == TotalMetrics) {
      return;
    }
    if (deleter_.empty()) {
      enqueue_batch();
      main_dispatcher_->post(refill);
    } else {
      retry_cb->scheduleCallbackNextIteration();
    }
  };
  retry_cb = main_dispatcher_->createSchedulableCallback([&]() { refill(); });

  // A 0ms timer enabled during iteration 1 fires during iteration 2. Without a
  // per-iteration budget, the same-iteration refills would delete every metric
  // before the timer could fire.
  uint32_t destroyed_when_timer_fired = 0;
  bool timer_fired = false;
  Event::TimerPtr timer = main_dispatcher_->createTimer([&]() {
    timer_fired = true;
    destroyed_when_timer_fired = destroyed_.load();
  });
  main_dispatcher_->post([&]() {
    timer->enableTimer(std::chrono::milliseconds(0));
    refill();
  });

  main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_TRUE(timer_fired);
  EXPECT_LE(destroyed_when_timer_fired, DeferredMetricDeleter::MaxStatsToFlushPerEvent + BatchSize);
  EXPECT_EQ(TotalMetrics, enqueued);
  EXPECT_EQ(TotalMetrics, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterRealDispatcherTest, ShutdownInterleavingWithPostDrain) {
  auto* metric = new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); });

  deleter_.sync().enable();
  deleter_.sync().waitOn(DeferredMetricDeleter::PostDrainSyncPoint);

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker =
      thread_factory.createThread([&]() { EXPECT_TRUE(deleter_.enqueue(metric)); });

  // Wait until the worker has enqueued the metric and unlocked `mutex_`, right
  // before calling `dispatcher.post()`.
  deleter_.sync().barrierOn(DeferredMetricDeleter::PostDrainSyncPoint);

  // Main thread shuts down and frees the enqueued metric while the worker is paused.
  deleter_.shutdown();
  EXPECT_EQ(1, destroyed_.load());

  deleter_.sync().signal(DeferredMetricDeleter::PostDrainSyncPoint);
  worker->join();

  // Pumping the stale callback posted after `shutdown()` must be a safe no-op.
  main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(1, destroyed_.load());
}

TEST_F(DeferredMetricDeleterRealDispatcherTest, ConcurrentMultiThreadEnqueueAndMainThreadDrain) {
  const std::thread::id main_thread_id = std::this_thread::get_id();

  constexpr uint32_t NumThreads = 8;
  constexpr uint32_t PerThread = 500;
  std::atomic<uint32_t> wrong_thread{0};
  std::atomic<uint32_t> finished_threads{0};
  absl::Notification go;

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  std::vector<Thread::ThreadPtr> threads;
  for (uint32_t t = 0; t < NumThreads; ++t) {
    threads.push_back(thread_factory.createThread([&]() {
      go.WaitForNotification();
      for (uint32_t i = 0; i < PerThread; ++i) {
        EXPECT_TRUE(deleter_.enqueue(new FakeMetric(symbol_table_, [&]() {
          if (std::this_thread::get_id() != main_thread_id) {
            wrong_thread.fetch_add(1);
          }
          destroyed_.fetch_add(1);
        })));
      }
      finished_threads.fetch_add(1, std::memory_order_release);
    }));
  }

  go.Notify();
  while (finished_threads.load(std::memory_order_acquire) < NumThreads) {
    main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  for (auto& thread : threads) {
    thread->join();
  }
  main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(NumThreads * PerThread, destroyed_.load());
  EXPECT_EQ(0, wrong_thread.load());
  EXPECT_TRUE(deleter_.empty());
}

} // namespace
} // namespace Stats
} // namespace Envoy
