#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "source/common/stats/deferred_metric_deleter.h"
#include "source/common/stats/null_counter.h"
#include "source/common/stats/symbol_table.h"

#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::ElementsAre;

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

// Uses a real dispatcher, run only by the test thread, as the main thread. The deleter arms its
// flush timer from a posted callback and deletes one chunk each time the timer fires, so nothing
// is deleted until the test runs `main_dispatcher_`.
class DeferredMetricDeleterTest : public testing::Test {
protected:
  static constexpr size_t ChunkSize = DeferredMetricDeleter::MaxStatsToFlushPerEvent;

  DeferredMetricDeleterTest() { deleter_.initialize(*main_dispatcher_); }

  FakeMetric* newCountedMetric() {
    return new FakeMetric(symbol_table_, [this]() { destroyed_.fetch_add(1); });
  }

  void enqueueCountedMetrics(size_t count) {
    for (size_t i = 0; i < count; ++i) {
      EXPECT_TRUE(deleter_.enqueue(newCountedMetric()));
    }
  }

  // Runs event-loop iterations until there is nothing left to do, or until a callback calls
  // `main_dispatcher_->exit()`.
  void runMain() { main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock); }

  // From the deleter's before-chunk callback, logs the chunk size and posts a marker. A callback
  // posted during an event-loop iteration runs later in that same iteration, while a zero-delay
  // timer re-armed during it fires on the next one. So chunk and marker entries alternate in
  // `events_` only if each iteration deletes at most one chunk.
  void logChunksAndPostMarkers() {
    on_chunk_ = [this](const std::vector<Metric*>& chunk) {
      events_.push_back(absl::StrCat("chunk:", chunk.size()));
      main_dispatcher_->post([this]() { events_.push_back("marker"); });
    };
  }

  // Makes `runMain()` return after the event-loop iteration that deletes the next chunk.
  void exitAfterEachChunk() {
    on_chunk_ = [this](const std::vector<Metric*>&) { main_dispatcher_->exit(); };
  }

  SymbolTableImpl symbol_table_;
  Api::ApiPtr api_{Api::createApiForTest()};
  Event::DispatcherPtr main_dispatcher_{api_->allocateDispatcher("test_main")};
  std::atomic<uint32_t> destroyed_{0};
  std::vector<std::string> events_;
  std::function<void(const std::vector<Metric*>&)> on_chunk_;
  // Declared last so `~DeferredMetricDeleter()` deletes any queued metrics, and destroys its
  // flush timer, before the dispatcher and the state those metrics reference go away.
  DeferredMetricDeleter deleter_{[this](const std::vector<Metric*>& chunk) {
    if (on_chunk_) {
      on_chunk_(chunk);
    }
  }};
};

TEST_F(DeferredMetricDeleterTest, InactiveBeforeInitializeAndAfterShutdown) {
  DeferredMetricDeleter deleter;
  EXPECT_FALSE(deleter.active());
  EXPECT_TRUE(deleter.empty());

  auto metric = std::make_unique<FakeMetric>(symbol_table_, [this]() { destroyed_.fetch_add(1); });
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_TRUE(deleter.empty());

  deleter.initialize(*main_dispatcher_);
  EXPECT_TRUE(deleter.active());

  deleter.shutdown();
  EXPECT_FALSE(deleter.active());
  EXPECT_FALSE(deleter.enqueue(metric.get()));
  EXPECT_EQ(0, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, DeletesOnlyWhenMainDispatcherRuns) {
  enqueueCountedMetrics(3);
  EXPECT_FALSE(deleter_.empty());
  EXPECT_EQ(0, destroyed_.load());

  runMain();
  EXPECT_EQ(3, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());

  // Once the queue is empty, the next metric schedules a new flush.
  enqueueCountedMetrics(1);
  EXPECT_EQ(3, destroyed_.load());
  runMain();
  EXPECT_EQ(4, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, DeletesOneChunkPerEventLoopIteration) {
  logChunksAndPostMarkers();
  constexpr size_t TotalMetrics = ChunkSize * 2 + 500;
  enqueueCountedMetrics(TotalMetrics);

  runMain();
  const std::string full_chunk = absl::StrCat("chunk:", ChunkSize);
  EXPECT_THAT(events_,
              ElementsAre(full_chunk, "marker", full_chunk, "marker", "chunk:500", "marker"));
  EXPECT_EQ(TotalMetrics, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, ShutdownDeletesRemainingChunks) {
  exitAfterEachChunk();
  constexpr size_t TotalMetrics = ChunkSize * 2 + 500;
  enqueueCountedMetrics(TotalMetrics);

  // The first iteration deletes one chunk and re-arms the flush timer.
  runMain();
  EXPECT_EQ(ChunkSize, destroyed_.load());
  EXPECT_FALSE(deleter_.empty());

  // Metrics enqueued while a flush is pending join the queue.
  constexpr size_t ExtraMetrics = 100;
  enqueueCountedMetrics(ExtraMetrics);

  // `shutdown()` destroys the armed timer and deletes everything still queued.
  deleter_.shutdown();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());

  // Nothing is left for the main dispatcher to run.
  runMain();
  EXPECT_EQ(TotalMetrics + ExtraMetrics, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, FifoOrderingAcrossChunks) {
  // Each metric logs its label to `events_` when deleted.
  auto enqueue_batch = [this](absl::string_view prefix, size_t count) {
    for (size_t i = 0; i < count; ++i) {
      std::string label = absl::StrCat(prefix, i);
      EXPECT_TRUE(deleter_.enqueue(new FakeMetric(
          symbol_table_, [this, label = std::move(label)]() { events_.push_back(label); })));
    }
  };

  exitAfterEachChunk();
  constexpr size_t Batch1Size = ChunkSize + 500;
  enqueue_batch("batch1.", Batch1Size);

  // The first iteration deletes the oldest chunk (batch1.0 .. batch1.999).
  runMain();
  ASSERT_EQ(ChunkSize, events_.size());
  EXPECT_EQ("batch1.0", events_.front());
  EXPECT_EQ(absl::StrCat("batch1.", ChunkSize - 1), events_.back());

  // Enqueue 1,200 newer metrics while 500 batch1 metrics remain.
  constexpr size_t Batch2Size = ChunkSize + 200;
  enqueue_batch("batch2.", Batch2Size);

  // The remaining batch1 metrics are deleted before batch2 rather than starving behind it.
  on_chunk_ = nullptr;
  runMain();
  ASSERT_EQ(Batch1Size + Batch2Size, events_.size());
  EXPECT_EQ(absl::StrCat("batch1.", ChunkSize), events_[ChunkSize]);
  EXPECT_EQ(absl::StrCat("batch1.", Batch1Size - 1), events_[Batch1Size - 1]);
  EXPECT_EQ("batch2.0", events_[Batch1Size]);
  EXPECT_EQ(absl::StrCat("batch2.", Batch2Size - 1), events_.back());
}

TEST_F(DeferredMetricDeleterTest, BeforeChunkCallbackRunsBeforeEachChunk) {
  // Records each chunk's size and how many metrics were deleted before it.
  std::vector<std::pair<size_t, size_t>> chunks;
  on_chunk_ = [&](const std::vector<Metric*>& chunk) {
    chunks.emplace_back(chunk.size(), destroyed_.load());
  };
  enqueueCountedMetrics(ChunkSize + 2);

  runMain();
  const std::vector<std::pair<size_t, size_t>> expected = {{ChunkSize, 0}, {2, ChunkSize}};
  EXPECT_EQ(expected, chunks);

  // `shutdown()` deletes synchronously without invoking the callback.
  chunks.clear();
  enqueueCountedMetrics(1);
  deleter_.shutdown();
  EXPECT_TRUE(chunks.empty());
  EXPECT_EQ(ChunkSize + 3, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, ReleaseAfterQueueEmptiesWaitsForNextIteration) {
  // The only chunk's callback posts a release, which runs later in the same event-loop iteration,
  // after the queue has emptied. That release schedules a new flush, which must not run until a
  // later iteration: the marker it posts right after enqueueing runs before the new chunk.
  bool released = false;
  on_chunk_ = [&](const std::vector<Metric*>& chunk) {
    events_.push_back(absl::StrCat("chunk:", chunk.size()));
    if (!released) {
      released = true;
      main_dispatcher_->post([this]() {
        events_.push_back("release");
        enqueueCountedMetrics(5);
        main_dispatcher_->post([this]() { events_.push_back("marker"); });
      });
    }
  };
  enqueueCountedMetrics(10);

  runMain();
  EXPECT_THAT(events_, ElementsAre("chunk:10", "release", "marker", "chunk:5"));
  EXPECT_EQ(15, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, DestroyedWithPostOrTimerPendingIsSafe) {
  // A deleter destroyed before the main dispatcher runs its posted callback deletes its metrics,
  // and the callback then does nothing.
  {
    DeferredMetricDeleter deleter;
    deleter.initialize(*main_dispatcher_);
    EXPECT_TRUE(deleter.enqueue(newCountedMetric()));
  }
  EXPECT_EQ(1, destroyed_.load());
  runMain();
  EXPECT_EQ(1, destroyed_.load());

  // A deleter destroyed while its flush timer is armed cancels the timer.
  {
    DeferredMetricDeleter deleter(
        [this](const std::vector<Metric*>&) { main_dispatcher_->exit(); });
    deleter.initialize(*main_dispatcher_);
    for (size_t i = 0; i < ChunkSize + 1; ++i) {
      EXPECT_TRUE(deleter.enqueue(newCountedMetric()));
    }
    runMain();
    EXPECT_EQ(ChunkSize + 1, destroyed_.load());
  }
  EXPECT_EQ(ChunkSize + 2, destroyed_.load());
  runMain();
  EXPECT_EQ(ChunkSize + 2, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, ReinitializeAfterShutdown) {
  enqueueCountedMetrics(1);
  deleter_.shutdown();
  EXPECT_EQ(1, destroyed_.load());

  // The callback posted before `shutdown()` does nothing; the new one schedules the flush.
  deleter_.initialize(*main_dispatcher_);
  enqueueCountedMetrics(1);
  EXPECT_EQ(1, destroyed_.load());
  runMain();
  EXPECT_EQ(2, destroyed_.load());
  EXPECT_TRUE(deleter_.empty());
}

TEST_F(DeferredMetricDeleterTest, ShutdownWhileWorkerIsAboutToPost) {
  auto* metric = newCountedMetric();
  deleter_.sync().enable();
  deleter_.sync().waitOn(DeferredMetricDeleter::BeforePostSyncPoint);

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker =
      thread_factory.createThread([&]() { EXPECT_TRUE(deleter_.enqueue(metric)); });

  // Wait until the worker has enqueued the metric and released the lock, right before it posts
  // to the main dispatcher.
  deleter_.sync().barrierOn(DeferredMetricDeleter::BeforePostSyncPoint);

  // The main thread shuts down and deletes the queued metric while the worker is paused.
  deleter_.shutdown();
  EXPECT_EQ(1, destroyed_.load());

  deleter_.sync().signal(DeferredMetricDeleter::BeforePostSyncPoint);
  worker->join();

  // The callback the worker posted after `shutdown()` does nothing.
  runMain();
  EXPECT_EQ(1, destroyed_.load());
}

TEST_F(DeferredMetricDeleterTest, ConcurrentEnqueueFromWorkersDeletesOnMainThread) {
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
    runMain();
  }
  for (auto& thread : threads) {
    thread->join();
  }
  while (!deleter_.empty()) {
    runMain();
  }

  EXPECT_EQ(NumThreads * PerThread, destroyed_.load());
  EXPECT_EQ(0, wrong_thread.load());
}

} // namespace
} // namespace Stats
} // namespace Envoy
