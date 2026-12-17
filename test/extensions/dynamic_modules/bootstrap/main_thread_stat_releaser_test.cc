#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "source/common/stats/symbol_table.h"
#include "source/extensions/bootstrap/dynamic_modules/main_thread_stat_releaser.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace DynamicModules {
namespace {

class MainThreadStatReleaserTest : public testing::Test {
protected:
  Stats::CounterSharedPtr makeCounter(absl::string_view name) {
    return alloc_.makeCounter(pool_.add(name), Stats::StatName(), {});
  }

  Stats::GaugeSharedPtr makeGauge(absl::string_view name) {
    return alloc_.makeGauge(pool_.add(name), Stats::StatName(), {},
                            Stats::Gauge::ImportMode::Accumulate);
  }

  // Hands `stats` over on another thread, as a module iterating off the main thread does.
  template <class StatSharedPtr> void releaseOnAnotherThread(std::vector<StatSharedPtr> stats) {
    Thread::threadFactoryForTest()
        .createThread([this, &stats]() { releaser_->release(std::move(stats)); })
        ->join();
  }

  void runMainThread() { dispatcher_->run(Event::Dispatcher::RunType::NonBlock); }

  Stats::SymbolTableImpl symbol_table_;
  Stats::StatNamePool pool_{symbol_table_};
  std::thread::id counter_destroyed_on_;
  Stats::TestUtil::HookedCounterAllocator alloc_{
      symbol_table_, [this]() { counter_destroyed_on_ = std::this_thread::get_id(); }};
  // Declared after the allocator, so that pending releases are destroyed before it.
  Api::ApiPtr api_{Api::createApiForTest()};
  Event::DispatcherPtr dispatcher_{api_->allocateDispatcher("main_thread")};
  std::shared_ptr<MainThreadStatReleaser> releaser_{
      std::make_shared<MainThreadStatReleaser>(*dispatcher_)};
};

// The references handed over are held until the main thread runs.
TEST_F(MainThreadStatReleaserTest, ReleasesWhenMainThreadRuns) {
  Stats::CounterSharedPtr counter = makeCounter("counter");
  Stats::GaugeSharedPtr gauge = makeGauge("gauge");
  releaseOnAnotherThread(std::vector{counter});
  releaseOnAnotherThread(std::vector{gauge});
  EXPECT_EQ(2, counter->use_count());
  EXPECT_EQ(2, gauge->use_count());
  runMainThread();
  EXPECT_EQ(1, counter->use_count());
  EXPECT_EQ(1, gauge->use_count());
}

// A stat whose last reference was handed over is destroyed on the main thread.
TEST_F(MainThreadStatReleaserTest, DestroysStatOnMainThread) {
  std::vector<Stats::CounterSharedPtr> counters;
  counters.push_back(makeCounter("counter"));
  releaseOnAnotherThread(std::move(counters));
  EXPECT_EQ(std::thread::id(), counter_destroyed_on_);
  runMainThread();
  EXPECT_EQ(std::this_thread::get_id(), counter_destroyed_on_);
}

// Until the main thread runs, one reference per stat is held, however many times the same stat is
// handed over.
TEST_F(MainThreadStatReleaserTest, HoldsOneReferencePerStat) {
  Stats::CounterSharedPtr first = makeCounter("first");
  Stats::CounterSharedPtr second = makeCounter("second");
  Stats::GaugeSharedPtr gauge = makeGauge("gauge");
  releaseOnAnotherThread(std::vector{first});
  releaseOnAnotherThread(std::vector{gauge});
  releaseOnAnotherThread(std::vector{first, second});
  releaseOnAnotherThread(std::vector{gauge});
  releaseOnAnotherThread(std::vector{first, second});
  EXPECT_EQ(2, first->use_count());
  EXPECT_EQ(2, second->use_count());
  EXPECT_EQ(2, gauge->use_count());
  runMainThread();
  EXPECT_EQ(1, first->use_count());
  EXPECT_EQ(1, second->use_count());
  EXPECT_EQ(1, gauge->use_count());
}

// Stats handed over after the main thread has run are released by the next main thread run.
TEST_F(MainThreadStatReleaserTest, ReleasesAgainAfterMainThreadRuns) {
  Stats::CounterSharedPtr counter = makeCounter("counter");
  releaseOnAnotherThread(std::vector{counter});
  runMainThread();
  releaseOnAnotherThread(std::vector{counter});
  EXPECT_EQ(2, counter->use_count());
  runMainThread();
  EXPECT_EQ(1, counter->use_count());
}

// The release posted to the main thread keeps `MainThreadStatReleaser` alive.
TEST_F(MainThreadStatReleaserTest, PostedReleaseOutlivesOwner) {
  Stats::CounterSharedPtr counter = makeCounter("counter");
  releaseOnAnotherThread(std::vector{counter});
  releaser_.reset();
  EXPECT_EQ(2, counter->use_count());
  runMainThread();
  EXPECT_EQ(1, counter->use_count());
}

// Threads may hand over stats while the main thread releases them.
TEST_F(MainThreadStatReleaserTest, ConcurrentReleases) {
  Stats::CounterSharedPtr counter = makeCounter("counter");
  Stats::GaugeSharedPtr gauge = makeGauge("gauge");
  constexpr int NumThreads = 4;
  std::atomic<int> running{NumThreads};
  std::vector<Thread::ThreadPtr> threads;
  for (int i = 0; i < NumThreads; ++i) {
    threads.push_back(
        Thread::threadFactoryForTest().createThread([this, &counter, &gauge, &running]() {
          for (int j = 0; j < 100; ++j) {
            releaser_->release(std::vector{counter});
            releaser_->release(std::vector{gauge});
          }
          --running;
        }));
  }
  while (running > 0) {
    runMainThread();
  }
  for (Thread::ThreadPtr& thread : threads) {
    thread->join();
  }
  runMainThread();
  EXPECT_EQ(1, counter->use_count());
  EXPECT_EQ(1, gauge->use_count());
}

} // namespace
} // namespace DynamicModules
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
