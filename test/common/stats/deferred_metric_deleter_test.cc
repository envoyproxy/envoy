#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "source/common/common/assert.h"
#include "source/common/stats/deferred_metric_deleter.h"
#include "source/common/stats/symbol_table.h"

#include "test/mocks/event/mocks.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ElementsAre;
using testing::NiceMock;

namespace Envoy {
namespace Stats {
namespace {

class FakeMetric : public Metric {
public:
  explicit FakeMetric(std::function<void()> on_destroy) : on_destroy_(std::move(on_destroy)) {}
  ~FakeMetric() override {
    if (on_destroy_) {
      on_destroy_();
    }
  }

  // RefcountInterface
  void incRefCount() override {}
  bool decRefCount() override { return false; }
  uint32_t use_count() const override { return 0; }

  // Metric
  std::string name() const override { return ""; }
  StatName statName() const override { return StatName(); }
  TagVector tags() const override { return {}; }
  std::string tagExtractedName() const override { return ""; }
  StatName tagExtractedStatName() const override { return StatName(); }
  void iterateTagStatNames(const TagStatNameIterFn&) const override {}
  bool used() const override { return false; }
  void markUnused() override {}
  bool hidden() const override { return false; }
  bool noTagExtraction() const override { return false; }
  void markAsNoTagExtraction() override {}
  SymbolTable& symbolTable() override { PANIC("not implemented"); }
  const SymbolTable& constSymbolTable() const override { PANIC("not implemented"); }

private:
  std::function<void()> on_destroy_;
};

TEST(DeferredMetricDeleterTest, InactiveBeforeInitializeAndAfterShutdown) {
  DeferredMetricDeleter deleter;
  EXPECT_FALSE(deleter.active());
  EXPECT_TRUE(deleter.empty());

  uint32_t destroyed = 0;
  auto metric = std::make_unique<FakeMetric>([&]() { ++destroyed; });
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_EQ(0, destroyed);
  EXPECT_TRUE(deleter.empty());

  NiceMock<Event::MockDispatcher> dispatcher;
  deleter.initialize(dispatcher);
  EXPECT_TRUE(deleter.active());

  deleter.shutdown();
  EXPECT_FALSE(deleter.active());
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_EQ(0, destroyed);
}

TEST(DeferredMetricDeleterTest, CoalescesEnqueuesAndReArmsAfterDrain) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  DeferredMetricDeleter deleter;
  deleter.initialize(dispatcher);

  uint32_t destroyed = 0;
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++destroyed; })));
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++destroyed; })));
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++destroyed; })));

  // Multiple enqueues coalesce into a single post(); none are deleted yet.
  ASSERT_EQ(1, posted_callbacks.size());
  EXPECT_FALSE(deleter.empty());
  EXPECT_EQ(0, destroyed);

  auto cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  cb();
  EXPECT_EQ(3, destroyed);
  EXPECT_TRUE(deleter.empty());
  EXPECT_TRUE(posted_callbacks.empty());

  // Enqueuing again after draining posts a fresh callback.
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++destroyed; })));
  ASSERT_EQ(1, posted_callbacks.size());
  cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  cb();
  EXPECT_EQ(4, destroyed);
  EXPECT_TRUE(deleter.empty());

  deleter.shutdown();
}

TEST(DeferredMetricDeleterTest, ChunkedDrainingAndShutdown) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  DeferredMetricDeleter deleter;
  deleter.initialize(dispatcher);

  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxDeletesPerChunk * 2 + 500;
  std::atomic<uint32_t> destroyed{0};
  std::atomic<std::thread::id> destroyed_thread{};
  for (size_t i = 0; i < TotalMetrics; ++i) {
    EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() {
      destroyed_thread.store(std::this_thread::get_id());
      destroyed.fetch_add(1);
    })));
  }

  ASSERT_EQ(1, posted_callbacks.size());
  EXPECT_EQ(0, destroyed.load());

  // First tick deletes MaxDeletesPerChunk (1,000) metrics and schedules
  // the continuation for the next event-loop iteration rather than posting.
  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  EXPECT_CALL(*next_drain_cb, scheduleCallbackNextIteration()).Times(2);
  auto drain_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  drain_cb();
  EXPECT_EQ(DeferredMetricDeleter::MaxDeletesPerChunk, destroyed.load());
  EXPECT_EQ(std::this_thread::get_id(), destroyed_thread.load());
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Second tick runs the continuation callback, deletes another 1,000 metrics,
  // and schedules one more next-iteration continuation for the last 500.
  next_drain_cb->invokeCallback();
  EXPECT_EQ(DeferredMetricDeleter::MaxDeletesPerChunk * 2, destroyed.load());
  EXPECT_TRUE(posted_callbacks.empty());
  EXPECT_TRUE(next_drain_cb->enabled_);

  // Enqueuing more metrics while yielding must not issue a same-iteration post().
  constexpr size_t ExtraMetrics = 100;
  for (size_t i = 0; i < ExtraMetrics; ++i) {
    EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { destroyed.fetch_add(1); })));
  }
  EXPECT_TRUE(posted_callbacks.empty());

  // shutdown() cancels/destroys the continuation callback and synchronously
  // deletes all remaining 600 metrics.
  deleter.shutdown();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed.load());
  EXPECT_TRUE(deleter.empty());

  // Invoking a stale posted callback after shutdown() must be a safe no-op.
  drain_cb();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed.load());
}

TEST(DeferredMetricDeleterTest, FifoOrderingAcrossChunks) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  DeferredMetricDeleter deleter;
  deleter.initialize(dispatcher);

  std::vector<std::string> destroyed_names;
  constexpr size_t Batch1Size = DeferredMetricDeleter::MaxDeletesPerChunk + 500;
  for (size_t i = 0; i < Batch1Size; ++i) {
    std::string label = absl::StrCat("batch1.", i);
    EXPECT_TRUE(deleter.enqueue(
        new FakeMetric([&, label = std::move(label)]() { destroyed_names.push_back(label); })));
  }
  ASSERT_EQ(1, posted_callbacks.size());

  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  auto drain_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();

  // Tick 1 deletes the oldest 1,000 entries (batch1.0 .. batch1.999).
  drain_cb();
  ASSERT_EQ(DeferredMetricDeleter::MaxDeletesPerChunk, destroyed_names.size());
  EXPECT_EQ("batch1.0", destroyed_names.front());
  EXPECT_EQ(absl::StrCat("batch1.", DeferredMetricDeleter::MaxDeletesPerChunk - 1),
            destroyed_names.back());

  // Enqueue 1,200 newer metrics (> MaxDeletesPerChunk) while 500 batch1 metrics remain.
  constexpr size_t Batch2Size = DeferredMetricDeleter::MaxDeletesPerChunk + 200;
  for (size_t i = 0; i < Batch2Size; ++i) {
    std::string label = absl::StrCat("batch2.", i);
    EXPECT_TRUE(deleter.enqueue(
        new FakeMetric([&, label = std::move(label)]() { destroyed_names.push_back(label); })));
  }

  // Tick 2 drains the remaining 500 batch1 metrics first (FIFO) rather than
  // starving them behind batch2.
  next_drain_cb->invokeCallback();
  ASSERT_EQ(DeferredMetricDeleter::MaxDeletesPerChunk * 2, destroyed_names.size());
  EXPECT_EQ(absl::StrCat("batch1.", DeferredMetricDeleter::MaxDeletesPerChunk),
            destroyed_names[DeferredMetricDeleter::MaxDeletesPerChunk]);
  EXPECT_EQ(absl::StrCat("batch1.", Batch1Size - 1), destroyed_names[Batch1Size - 1]);
  EXPECT_EQ("batch2.0", destroyed_names[Batch1Size]);

  deleter.shutdown();
  EXPECT_EQ(Batch1Size + Batch2Size, destroyed_names.size());
}

TEST(DeferredMetricDeleterTest, ChunkedDrainingYieldsToEventLoop) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");

  DeferredMetricDeleter deleter;
  deleter.initialize(*main_dispatcher);

  constexpr size_t TotalMetrics = DeferredMetricDeleter::MaxDeletesPerChunk * 3 + 500;
  std::atomic<uint32_t> destroyed{0};
  for (size_t i = 0; i < TotalMetrics; ++i) {
    EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { destroyed.fetch_add(1); })));
  }

  // Enable a 0ms timer during iteration 1's post() phase. Because continuation
  // chunks use scheduleCallbackNextIteration() rather than post(), the timer
  // must fire on iteration 2 (after at most 2 chunks) instead of being starved
  // until all 3,500 metrics are deleted in iteration 1.
  uint32_t destroyed_when_timer_fired = 0;
  bool timer_fired = false;
  Event::TimerPtr timer = main_dispatcher->createTimer([&]() {
    timer_fired = true;
    destroyed_when_timer_fired = destroyed.load();
  });
  main_dispatcher->post([&]() { timer->enableTimer(std::chrono::milliseconds(0)); });

  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_TRUE(timer_fired);
  EXPECT_LE(destroyed_when_timer_fired, DeferredMetricDeleter::MaxDeletesPerChunk * 2);
  EXPECT_EQ(TotalMetrics, destroyed.load());

  deleter.shutdown();
}

TEST(DeferredMetricDeleterTest, BeforeChunkCallbackRunsBeforeEachChunk) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  std::vector<std::string> events;
  DeferredMetricDeleter deleter([&]() { events.push_back("before_chunk"); });
  deleter.initialize(dispatcher);

  // Enqueue two chunks: MaxDeletesPerChunk + 2 metrics.
  for (size_t i = 0; i < DeferredMetricDeleter::MaxDeletesPerChunk; ++i) {
    EXPECT_TRUE(deleter.enqueue(new FakeMetric([&, i]() {
      if (i == 0) {
        events.push_back("delete_chunk1_first");
      }
    })));
  }
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { events.push_back("delete_chunk2_0"); })));
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { events.push_back("delete_chunk2_1"); })));

  ASSERT_EQ(1, posted_callbacks.size());
  auto* next_drain_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  auto drain_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();

  drain_cb();
  EXPECT_THAT(events, ElementsAre("before_chunk", "delete_chunk1_first"));

  next_drain_cb->invokeCallback();
  EXPECT_THAT(events, ElementsAre("before_chunk", "delete_chunk1_first", "before_chunk",
                                  "delete_chunk2_0", "delete_chunk2_1"));

  // shutdown() drains synchronously without invoking before_chunk_cb_.
  events.clear();
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { events.push_back("shutdown_delete"); })));
  deleter.shutdown();
  EXPECT_THAT(events, ElementsAre("shutdown_delete"));
}

TEST(DeferredMetricDeleterTest, ReinitializeInvalidatesStaleEpochCallback) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::deque<Event::PostCb> posted_callbacks;
  ON_CALL(dispatcher, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  DeferredMetricDeleter deleter;
  deleter.initialize(dispatcher);

  uint32_t epoch1_destroyed = 0;
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++epoch1_destroyed; })));
  ASSERT_EQ(1, posted_callbacks.size());
  auto stale_epoch1_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();

  deleter.shutdown();
  EXPECT_EQ(1, epoch1_destroyed);

  // Re-initialize and enqueue a metric in epoch 2.
  deleter.initialize(dispatcher);
  uint32_t epoch2_destroyed = 0;
  EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() { ++epoch2_destroyed; })));
  ASSERT_EQ(1, posted_callbacks.size());

  // Running the stale epoch 1 callback must not drain epoch 2's queue.
  stale_epoch1_cb();
  EXPECT_EQ(0, epoch2_destroyed);

  auto epoch2_cb = std::move(posted_callbacks.front());
  posted_callbacks.pop_front();
  epoch2_cb();
  EXPECT_EQ(1, epoch2_destroyed);

  deleter.shutdown();
}

TEST(DeferredMetricDeleterTest, ShutdownInterleavingWithPostDrain) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");

  DeferredMetricDeleter deleter;
  deleter.initialize(*main_dispatcher);

  std::atomic<uint32_t> destroyed{0};
  auto* metric = new FakeMetric([&]() { destroyed.fetch_add(1); });

  deleter.sync().enable();
  deleter.sync().waitOn(DeferredMetricDeleter::PostDrainSyncPoint);

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker =
      thread_factory.createThread([&]() { EXPECT_TRUE(deleter.enqueue(metric)); });

  // Wait until the worker has enqueued the metric and unlocked mutex_, right
  // before calling dispatcher.post().
  deleter.sync().barrierOn(DeferredMetricDeleter::PostDrainSyncPoint);

  // Main thread shuts down and frees the enqueued metric while the worker is paused.
  deleter.shutdown();
  EXPECT_EQ(1, destroyed.load());

  deleter.sync().signal(DeferredMetricDeleter::PostDrainSyncPoint);
  worker->join();

  // Pumping the stale callback posted after shutdown() must be a safe no-op.
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(1, destroyed.load());
}

TEST(DeferredMetricDeleterTest, ConcurrentMultiThreadEnqueueAndMainThreadDrain) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  const std::thread::id main_thread_id = std::this_thread::get_id();

  DeferredMetricDeleter deleter;
  deleter.initialize(*main_dispatcher);

  constexpr uint32_t NumThreads = 8;
  constexpr uint32_t PerThread = 500;
  std::atomic<uint32_t> destroyed{0};
  std::atomic<uint32_t> wrong_thread{0};
  std::atomic<uint32_t> finished_threads{0};
  absl::Notification go;

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  std::vector<Thread::ThreadPtr> threads;
  for (uint32_t t = 0; t < NumThreads; ++t) {
    threads.push_back(thread_factory.createThread([&]() {
      go.WaitForNotification();
      for (uint32_t i = 0; i < PerThread; ++i) {
        EXPECT_TRUE(deleter.enqueue(new FakeMetric([&]() {
          if (std::this_thread::get_id() != main_thread_id) {
            wrong_thread.fetch_add(1);
          }
          destroyed.fetch_add(1);
        })));
      }
      finished_threads.fetch_add(1, std::memory_order_release);
    }));
  }

  go.Notify();
  while (finished_threads.load(std::memory_order_acquire) < NumThreads) {
    main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  }
  for (auto& thread : threads) {
    thread->join();
  }
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(NumThreads * PerThread, destroyed.load());
  EXPECT_EQ(0, wrong_thread.load());
  EXPECT_TRUE(deleter.empty());

  deleter.shutdown();
}

} // namespace
} // namespace Stats
} // namespace Envoy
