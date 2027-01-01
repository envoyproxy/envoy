#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

#include "source/common/stats/main_thread_release.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/stats/real_thread_test_base.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/test_time.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {
namespace {

using testing::_;
using testing::NiceMock;

// Single-threaded tests on a store without stats threading, whose scopes release their stats as
// soon as they are destroyed.
class ReleaseOnMainThreadIfLastTest : public testing::Test {
protected:
  ScopeSharedPtr makeScopeWithStats() {
    ScopeSharedPtr scope = store_->createScope("scope.");
    scope->counterFromString("counter").inc();
    scope->gaugeFromString("gauge", Gauge::ImportMode::Accumulate).inc();
    scope->histogramFromString("histogram", Histogram::Unit::Unspecified).recordValue(1);
    return scope;
  }

  SymbolTableImpl symbol_table_;
  Allocator alloc_{symbol_table_};
  ThreadLocalStoreImplPtr store_{std::make_unique<ThreadLocalStoreImpl>(alloc_)};
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
};

// While a scope holds its stats, no snapshot reference is the last one, so all of them are dropped
// and nothing is posted to the main thread.
TEST_F(ReleaseOnMainThreadIfLastTest, DropsReferencesThatAreNotLast) {
  ScopeSharedPtr scope = makeScopeWithStats();
  CounterSharedPtr counter = TestUtility::findCounter(*store_, "scope.counter");
  const uint32_t counter_refs = counter->use_count();
  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(0);
  EXPECT_EQ(0, releaseOnMainThreadIfLast(store_->counters(), main_thread_dispatcher_));
  EXPECT_EQ(0, releaseOnMainThreadIfLast(store_->gauges(), main_thread_dispatcher_));
  EXPECT_EQ(0, releaseOnMainThreadIfLast(store_->histograms(), main_thread_dispatcher_));
  EXPECT_EQ(counter_refs, counter->use_count());
}

// Once the scope is gone, the snapshots hold the last references. Each snapshot posts them
// together, and the stats stay alive until the main thread releases them.
TEST_F(ReleaseOnMainThreadIfLastTest, PostsLastReferences) {
  ScopeSharedPtr scope = makeScopeWithStats();
  std::vector<CounterSharedPtr> counters = store_->counters();
  std::vector<GaugeSharedPtr> gauges = store_->gauges();
  std::vector<ParentHistogramSharedPtr> histograms = store_->histograms();
  scope.reset();

  std::vector<Event::PostCb> releases;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(3).WillRepeatedly([&](Event::PostCb cb) {
    releases.push_back(std::move(cb));
  });
  EXPECT_EQ(1, releaseOnMainThreadIfLast(std::move(counters), main_thread_dispatcher_));
  EXPECT_EQ(1, releaseOnMainThreadIfLast(std::move(gauges), main_thread_dispatcher_));
  EXPECT_EQ(1, releaseOnMainThreadIfLast(std::move(histograms), main_thread_dispatcher_));
  EXPECT_NE(nullptr, TestUtility::findCounter(*store_, "scope.counter"));
  EXPECT_NE(nullptr, TestUtility::findGauge(*store_, "scope.gauge"));
  EXPECT_NE(nullptr, TestUtility::findHistogram(*store_, "scope.histogram"));

  for (Event::PostCb& release : releases) {
    release();
  }
  EXPECT_EQ(nullptr, TestUtility::findCounter(*store_, "scope.counter"));
  EXPECT_EQ(nullptr, TestUtility::findGauge(*store_, "scope.gauge"));
  EXPECT_EQ(nullptr, TestUtility::findHistogram(*store_, "scope.histogram"));
}

// Tests with a real main thread and workers, modeled on ClusterShutdownCleanupStarvationTest in
// thread_local_store_test.cc. "Module threads" are threads not registered for thread-local storage
// that release snapshots of the store the way a dynamic module iterating stats off the main thread
// does. While stats threading is active, debug builds assert when a thread other than the main or
// test thread releases the last reference to a stat that no evictable scope held, so these tests
// also check that module threads never do.
class ReleaseOnMainThreadIfLastThreadsTest : public ThreadLocalRealThreadsMixin,
                                             public testing::Test {
protected:
  static constexpr uint32_t NumThreads = 4;
  static constexpr uint32_t NumModuleThreads = 4;

  ReleaseOnMainThreadIfLastThreadsTest()
      : ThreadLocalRealThreadsMixin(NumThreads), counter_name_(pool_.add("counter")),
        gauge_name_(pool_.add("gauge")), histogram_name_(pool_.add("histogram")),
        scoped_counter_name_(pool_.add("scope.counter")),
        scoped_gauge_name_(pool_.add("scope.gauge")), start_time_(time_system_.monotonicTime()) {}

  // Creates and destroys scopes holding a counter, a gauge, and a histogram. Runs on a worker.
  void createScopesWithStats() {
    for (uint32_t i = 0; i < NumScopes; ++i) {
      ScopeSharedPtr scope = store_->createScope("scope.");
      scope->counterFromStatName(counter_name_).inc();
      scope->gaugeFromStatName(gauge_name_, Gauge::ImportMode::Accumulate).inc();
      scope->histogramFromStatName(histogram_name_, Histogram::Unit::Unspecified).recordValue(1);
    }
  }

  // Snapshots all the stats in the store, and releases the snapshots.
  void releaseSnapshots() {
    num_posted_ += releaseOnMainThreadIfLast(store_->counters(), mainDispatcher());
    num_posted_ += releaseOnMainThreadIfLast(store_->gauges(), mainDispatcher());
    num_posted_ += releaseOnMainThreadIfLast(store_->histograms(), mainDispatcher());
  }

  void startModuleThreads() {
    for (uint32_t i = 0; i < NumModuleThreads; ++i) {
      module_threads_.push_back(Thread::threadFactoryForTest().createThread([this]() {
        while (!stop_module_threads_) {
          releaseSnapshots();
        }
      }));
    }
  }

  void stopModuleThreads() {
    stop_module_threads_ = true;
    for (Thread::ThreadPtr& thread : module_threads_) {
      thread->join();
    }
    module_threads_.clear();
  }

  // Waits for the main thread and the workers to finish cleaning up after the destroyed scopes,
  // and for the main thread to run the releases posted to it.
  void waitForCleanup() {
    // The main thread starts the cross-thread cache cleanup and runs the posted releases.
    mainDispatchBlock();
    // The workers clear their caches.
    tlsBlock();
    // The main thread releases the scopes' central caches.
    mainDispatchBlock();
  }

  // Checks that no references remain to the stats of the destroyed scopes.
  void expectStatsReleased() {
    // Looking up a released stat creates it afresh.
    EXPECT_EQ(1, alloc_.makeCounter(scoped_counter_name_, StatName(), {})->use_count());
    EXPECT_EQ(1,
              alloc_.makeGauge(scoped_gauge_name_, StatName(), {}, Gauge::ImportMode::Accumulate)
                  ->use_count());
    EXPECT_EQ(nullptr, TestUtility::findHistogram(*store_, "scope.histogram"));
  }

  std::chrono::seconds elapsedTime() {
    return std::chrono::duration_cast<std::chrono::seconds>(time_system_.monotonicTime() -
                                                            start_time_);
  }

  Event::TestRealTimeSystem time_system_;
  const StatName counter_name_;
  const StatName gauge_name_;
  const StatName histogram_name_;
  const StatName scoped_counter_name_;
  const StatName scoped_gauge_name_;
  const MonotonicTime start_time_;
  std::atomic<uint64_t> num_posted_{0};
  std::atomic<bool> stop_module_threads_{false};
  std::vector<Thread::ThreadPtr> module_threads_;
};

// Module threads release snapshots of the store while the workers create and destroy scopes, and
// while the main thread cleans up after them, so the snapshots' references race with the main
// thread's releases of the scopes' stats. Afterwards, no references remain.
TEST_F(ReleaseOnMainThreadIfLastThreadsTest, ModuleThreadsReleaseWhileScopesChurn) {
  startModuleThreads();
  for (uint32_t i = 0; i < NumIters && (i == 0 || elapsedTime() < std::chrono::seconds(5)); ++i) {
    runOnAllWorkersBlocking([this]() { createScopesWithStats(); });
    waitForCleanup();
  }
  stopModuleThreads();
  waitForCleanup();
  expectStatsReleased();
}

// The main thread is held back before it cleans up after any scope, so the destroyed scopes'
// central caches keep their stats alive. Module threads then never hold the last reference to a
// stat: they drop all of their references themselves, post nothing to the main thread, and leave
// no references behind, however many snapshots they release.
TEST_F(ReleaseOnMainThreadIfLastThreadsTest, NothingPostedWhileMainThreadCleanupIsBlocked) {
  store_->sync().enable();
  store_->sync().waitOn(ThreadLocalStoreImpl::MainDispatcherCleanupSync);
  startModuleThreads();
  uint32_t num_iters = 0;
  for (; num_iters < NumIters && (num_iters == 0 || elapsedTime() < std::chrono::seconds(5));
       ++num_iters) {
    runOnAllWorkersBlocking([this]() { createScopesWithStats(); });
  }
  stopModuleThreads();
  EXPECT_EQ(0, num_posted_.load());
  // Only the central cache of each destroyed scope references the counter, besides this lookup.
  EXPECT_EQ(num_iters * NumScopes * NumThreads + 1,
            alloc_.makeCounter(scoped_counter_name_, StatName(), {})->use_count());

  store_->sync().signal(ThreadLocalStoreImpl::MainDispatcherCleanupSync);
  waitForCleanup();
  expectStatsReleased();
}

// Workers race to release the only references to a stat whose scope is gone. However the
// decrements interleave, exactly one worker holds the last reference and posts it, and the main
// thread then destroys the stat.
TEST_F(ReleaseOnMainThreadIfLastThreadsTest, LastReferenceIsPostedOnce) {
  for (uint32_t i = 0; i < 1000 && (i == 0 || elapsedTime() < std::chrono::seconds(5)); ++i) {
    std::vector<std::vector<CounterSharedPtr>> snapshots(NumThreads);
    runOnMainBlocking([this, &snapshots]() {
      ScopeSharedPtr scope = store_->createScope("scope.");
      Counter& counter = scope->counterFromStatName(counter_name_);
      for (std::vector<CounterSharedPtr>& snapshot : snapshots) {
        snapshot.emplace_back(&counter);
      }
    });
    waitForCleanup();

    // Holds the main thread back, so that it does not run the posted release before the checks.
    absl::Notification unblock_main;
    auto wait_for_main = runOnMain([&unblock_main]() { unblock_main.WaitForNotification(); });
    std::atomic<uint32_t> next_snapshot{0};
    num_posted_ = 0;
    runOnAllWorkersBlocking([this, &snapshots, &next_snapshot]() {
      num_posted_ +=
          releaseOnMainThreadIfLast(std::move(snapshots[next_snapshot++]), mainDispatcher());
    });
    EXPECT_EQ(1, num_posted_.load()) << "index=" << i;
    // The posted reference keeps the stat alive, besides this lookup.
    EXPECT_EQ(2, alloc_.makeCounter(scoped_counter_name_, StatName(), {})->use_count())
        << "index=" << i;

    unblock_main.Notify();
    wait_for_main();
    mainDispatchBlock();
    EXPECT_EQ(1, alloc_.makeCounter(scoped_counter_name_, StatName(), {})->use_count())
        << "index=" << i;
  }
}

} // namespace
} // namespace Stats
} // namespace Envoy
