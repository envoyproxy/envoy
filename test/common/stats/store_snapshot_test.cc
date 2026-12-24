#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "source/common/stats/allocator.h"
#include "source/common/stats/histogram_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/null_counter.h"
#include "source/common/stats/null_gauge.h"
#include "source/common/stats/null_text_readout.h"
#include "source/common/stats/store_snapshot.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {
namespace {

using testing::_;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::NiceMock;
using testing::UnorderedElementsAre;

template <class StatType> std::vector<std::string> names(RangeView<StatType> stats) {
  std::vector<std::string> ret;
  for (const StatType& stat : stats) {
    ret.push_back(stat.name());
  }
  return ret;
}

class StoreSnapshotTest : public testing::Test {
protected:
  StoreSnapshotTest() : alloc_(symbol_table_), store_(alloc_) {}

  // Creates one stat of each type in a new scope, which only the returned pointer holds.
  ScopeSharedPtr makeStats(Store& store) {
    ScopeSharedPtr scope = store.rootScope()->createScope("scope");
    scope->counterFromString("counter").add(1);
    scope->gaugeFromString("gauge", Gauge::ImportMode::Accumulate).set(2);
    scope->textReadoutFromString("text_readout").set("text");
    scope->histogramFromString("histogram", Histogram::Unit::Unspecified);
    return scope;
  }

  // Returns the names of the store's counters, without holding references to them.
  std::vector<std::string> counterNames() {
    std::vector<std::string> ret;
    store_.forEachCounter(nullptr, [&ret](Counter& counter) { ret.push_back(counter.name()); });
    return ret;
  }

  SymbolTableImpl symbol_table_;
  Allocator alloc_;
  ThreadLocalStoreImpl store_;
};

TEST_F(StoreSnapshotTest, HoldsStatsAfterScopeRelease) {
  ScopeSharedPtr scope = makeStats(store_);
  auto snapshot = std::make_unique<StoreSnapshot>(store_, /*include_text_readouts=*/true);
  EXPECT_THAT(names(snapshot->counters()), ElementsAre("scope.counter"));
  EXPECT_THAT(names(snapshot->gauges()), ElementsAre("scope.gauge"));
  EXPECT_THAT(names(snapshot->textReadouts()), ElementsAre("scope.text_readout"));
  EXPECT_THAT(names(snapshot->histograms()), ElementsAre("scope.histogram"));

  // The snapshot holds the only references once the scope is released, so the stats stay
  // readable.
  scope.reset();
  const Counter& counter = snapshot->counters().front();
  EXPECT_EQ(1, counter.use_count());
  EXPECT_EQ(1, counter.value());
  const Gauge& gauge = snapshot->gauges().front();
  EXPECT_EQ(1, gauge.use_count());
  EXPECT_EQ(2, gauge.value());
  const TextReadout& text_readout = snapshot->textReadouts().front();
  EXPECT_EQ(1, text_readout.use_count());
  EXPECT_EQ("text", text_readout.value());
  EXPECT_EQ(1, snapshot->histograms().front().use_count());

  // Destroying the snapshot releases the stats.
  snapshot.reset();
  EXPECT_THAT(TestUtil::counters(store_), IsEmpty());
  EXPECT_THAT(TestUtil::gauges(store_), IsEmpty());
  EXPECT_THAT(TestUtil::textReadouts(store_), IsEmpty());
  EXPECT_THAT(TestUtil::histograms(store_), IsEmpty());
}

TEST_F(StoreSnapshotTest, ExcludesTextReadouts) {
  ScopeSharedPtr scope = makeStats(store_);
  const StoreSnapshot snapshot(store_, /*include_text_readouts=*/false);
  EXPECT_THAT(names(snapshot.counters()), ElementsAre("scope.counter"));
  EXPECT_THAT(snapshot.textReadouts(), IsEmpty());
}

TEST_F(StoreSnapshotTest, IsolatedStore) {
  IsolatedStoreImpl store(symbol_table_);
  ScopeSharedPtr scope = makeStats(store);
  const StoreSnapshot snapshot(store, /*include_text_readouts=*/true);
  EXPECT_THAT(names(snapshot.counters()), ElementsAre("scope.counter"));
  EXPECT_THAT(names(snapshot.gauges()), ElementsAre("scope.gauge"));
  EXPECT_THAT(names(snapshot.textReadouts()), ElementsAre("scope.text_readout"));
  // An isolated store does not iterate its histograms.
  EXPECT_THAT(snapshot.histograms(), IsEmpty());
}

TEST_F(StoreSnapshotTest, ScopeSnapshotHoldsAcceptedStats) {
  ScopeSharedPtr scope = makeStats(store_);
  const Counter& rejected = scope->counterFromString("rejected");
  ScopeSnapshot snapshot;
  std::vector<const Counter*> accepted;
  snapshot.add<Counter>(*scope, [&accepted](Counter& counter) -> bool {
    if (counter.name() != "scope.counter") {
      return false;
    }
    accepted.push_back(&counter);
    return true;
  });
  const Histogram* histogram = nullptr;
  snapshot.add<Histogram>(*scope, [&histogram](Histogram& stat) -> bool {
    histogram = &stat;
    return true;
  });
  ASSERT_EQ(1, accepted.size());
  ASSERT_NE(nullptr, histogram);

  // The scope and the snapshot hold the accepted counter; only the scope holds the rejected one.
  EXPECT_EQ(2, accepted[0]->use_count());
  EXPECT_EQ(1, rejected.use_count());

  // The snapshot keeps the accepted stats alive after the scope releases them.
  scope.reset();
  EXPECT_EQ(1, accepted[0]->use_count());
  EXPECT_EQ(1, accepted[0]->value());
  EXPECT_EQ(1, histogram->use_count());
  EXPECT_EQ("scope.histogram", histogram->name());

  snapshot.clear();
  EXPECT_THAT(TestUtil::counters(store_), IsEmpty());
  EXPECT_THAT(TestUtil::histograms(store_), IsEmpty());
}

// Iterating a `RangeView` yields references, never owning pointers, and satisfies random-access
// iterator requirements.
static_assert(
    std::is_same_v<decltype(*std::declval<RangeView<Counter>::Iterator>()), const Counter&>);
static_assert(std::random_access_iterator<RangeView<Counter>::Iterator>);
static_assert(std::is_same_v<RangeView<Counter>::value_type, Counter>);
static_assert(std::is_same_v<RangeView<Counter>::const_reference, const Counter&>);

// A `RangeView` presents the stats of a vector of references in place, taking no references of its
// own, and supports random-access iteration.
TEST_F(StoreSnapshotTest, RangeViewPresentsStatsInPlace) {
  store_.rootScope()->counterFromString("a");
  store_.rootScope()->counterFromString("b");
  const std::vector<CounterSharedPtr> counters = TestUtil::counters(store_);
  ASSERT_EQ(2, counters.size());
  const uint32_t refs = counters[0]->use_count();

  const RangeView<Counter> view = counters;
  EXPECT_EQ(refs, counters[0]->use_count());
  EXPECT_FALSE(view.empty());
  EXPECT_EQ(2, view.size());
  EXPECT_EQ(counters[0].get(), &view.front());
  EXPECT_EQ(counters[1].get(), &view[1]);
  EXPECT_EQ(counters[0]->name(), view.begin()->name());

  std::vector<const Counter*> visited;
  for (const Counter& counter : view) {
    visited.push_back(&counter);
  }
  EXPECT_THAT(visited, ElementsAre(counters[0].get(), counters[1].get()));
  RangeView<Counter>::Iterator iter = view.begin();
  EXPECT_EQ(2, std::distance(view.begin(), view.end()));
  EXPECT_EQ(2, view.end() - view.begin());
  EXPECT_LT(view.begin(), view.end());
  EXPECT_LE(view.begin(), view.begin());
  EXPECT_GT(view.end(), view.begin());
  EXPECT_GE(view.end(), view.end());
  EXPECT_EQ(counters[1].get(), &iter[1]);
  EXPECT_EQ(counters[1].get(), &*(iter + 1));
  EXPECT_EQ(counters[1].get(), &*(1 + iter));
  EXPECT_EQ(counters[0].get(), &*iter++);
  EXPECT_EQ(counters[1].get(), &*iter);
  EXPECT_EQ(counters[0].get(), &*(iter - 1));
  EXPECT_EQ(view.end(), ++iter);
  EXPECT_EQ(counters[1].get(), &*--iter);
  EXPECT_EQ(counters[1].get(), &*iter--);
  EXPECT_EQ(view.begin(), iter);

  EXPECT_TRUE(RangeView<Counter>().empty());
  EXPECT_EQ(RangeView<Counter>().begin(), RangeView<Counter>().end());
}

TEST_F(StoreSnapshotTest, StatSnapshotHoldsStatsOfOneType) {
  ScopeSharedPtr scope = makeStats(store_);
  StatSnapshot<Counter> counters(store_);
  const StatSnapshot<Gauge> gauges(store_);
  EXPECT_THAT(names(counters.stats()), ElementsAre("scope.counter"));
  EXPECT_THAT(names(gauges.stats()), ElementsAre("scope.gauge"));

  // The scope and the snapshot hold the counter.
  const Counter& counter = counters.stats().front();
  EXPECT_EQ(2, counter.use_count());
  scope.reset();
  EXPECT_EQ(1, counter.use_count());
  EXPECT_EQ(1, counter.value());
}

// The references that are not the last ones to their stats are dropped right away, posting nothing
// to the main thread.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadDropsReferencesThatAreNotLast) {
  ScopeSharedPtr scope = makeStats(store_);
  StatSnapshot<Counter> counters(store_);
  StatSnapshot<Gauge> gauges(store_);
  StatSnapshot<ParentHistogram> histograms(store_);
  StatSnapshot<TextReadout> text_readouts(store_);
  const Counter& counter = counters.stats().front();
  const Gauge& gauge = gauges.stats().front();
  const ParentHistogram& histogram = histograms.stats().front();
  const TextReadout& text_readout = text_readouts.stats().front();
  EXPECT_EQ(2, counter.use_count());
  EXPECT_EQ(2, gauge.use_count());
  EXPECT_EQ(2, histogram.use_count());
  EXPECT_EQ(2, text_readout.use_count());

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher, post(_)).Times(0);
  EXPECT_EQ(0, counters.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, gauges.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, histograms.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, text_readouts.releaseOnMainThread(dispatcher));
  EXPECT_THAT(counters.stats(), IsEmpty());
  EXPECT_THAT(gauges.stats(), IsEmpty());
  EXPECT_THAT(histograms.stats(), IsEmpty());
  EXPECT_THAT(text_readouts.stats(), IsEmpty());
  EXPECT_EQ(1, counter.use_count());
  EXPECT_EQ(1, gauge.use_count());
  EXPECT_EQ(1, histogram.use_count());
  EXPECT_EQ(1, text_readout.use_count());
}

// A reference that may be the last one to its stat is posted to the main thread, which keeps the
// stat alive until the post runs. Meanwhile no other reference to the stat is the last one, so the
// stat is posted only once, however many snapshots are released.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadPostsLastReferencesOnce) {
  store_.rootScope()->counterFromString("root");
  store_.rootScope()->gaugeFromString("root_g", Gauge::ImportMode::Accumulate);
  store_.rootScope()->textReadoutFromString("root_t");
  store_.rootScope()->histogramFromString("root_h", Histogram::Unit::Unspecified);
  ScopeSharedPtr scope = makeStats(store_);

  StatSnapshot<Counter> first_counter(store_);
  StatSnapshot<Counter> second_counter(store_);
  StatSnapshot<Gauge> first_gauge(store_);
  StatSnapshot<Gauge> second_gauge(store_);
  StatSnapshot<ParentHistogram> first_hist(store_);
  StatSnapshot<ParentHistogram> second_hist(store_);
  StatSnapshot<TextReadout> first_text(store_);
  StatSnapshot<TextReadout> second_text(store_);
  scope.reset();

  NiceMock<Event::MockDispatcher> dispatcher;
  std::vector<Event::PostCb> posted;
  // All four stat types coalesce onto the dispatcher's shared release queue, issuing one post.
  EXPECT_CALL(dispatcher, post(_)).WillOnce([&posted](Event::PostCb cb) {
    posted.push_back(std::move(cb));
  });
  // The second snapshot also holds the scope's stats, so the first one's references are not last.
  EXPECT_EQ(0, first_counter.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, first_gauge.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, first_hist.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, first_text.releaseOnMainThread(dispatcher));

  // The second snapshots hold the last references to the scope's stats, but not to the root ones.
  EXPECT_EQ(1, second_counter.releaseOnMainThread(dispatcher));
  EXPECT_EQ(1, second_gauge.releaseOnMainThread(dispatcher));
  EXPECT_EQ(1, second_hist.releaseOnMainThread(dispatcher));
  EXPECT_EQ(1, second_text.releaseOnMainThread(dispatcher));
  ASSERT_EQ(1, posted.size());
  EXPECT_THAT(counterNames(), UnorderedElementsAre("root", "scope.counter"));

  // While the scope's stats wait in the queue, new snapshots still list them, but releasing those
  // snapshots posts nothing more.
  StatSnapshot<Counter> third_counter(store_);
  StatSnapshot<Gauge> third_gauge(store_);
  StatSnapshot<ParentHistogram> third_hist(store_);
  StatSnapshot<TextReadout> third_text(store_);
  EXPECT_THAT(names(third_counter.stats()), UnorderedElementsAre("root", "scope.counter"));
  EXPECT_EQ(0, third_counter.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, third_gauge.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, third_hist.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, third_text.releaseOnMainThread(dispatcher));

  // Running the post releases all four of the scope's stats.
  for (Event::PostCb& cb : posted) {
    cb();
  }
  EXPECT_THAT(counterNames(), ElementsAre("root"));
  EXPECT_EQ(1, TestUtil::gauges(store_).size());
  EXPECT_EQ(1, TestUtil::histograms(store_).size());
  EXPECT_EQ(1, TestUtil::textReadouts(store_).size());
}

// `RefcountHelper`-backed stats (Null*Impl and mocks) implement `decRefCountIfNotLast()`, so
// non-last references are dropped locally rather than posted.
TEST_F(StoreSnapshotTest, RefcountHelperStatsDropNonLastReferences) {
  auto null_counter = RefcountPtr<NullCounterImpl>::make(symbol_table_);
  auto null_counter_copy = null_counter;
  EXPECT_TRUE(null_counter_copy.resetIfNotLast());
  EXPECT_EQ(nullptr, null_counter_copy);
  EXPECT_EQ(1, null_counter.use_count());
  EXPECT_FALSE(null_counter.resetIfNotLast());

  auto null_gauge = RefcountPtr<NullGaugeImpl>::make(symbol_table_);
  auto null_gauge_copy = null_gauge;
  EXPECT_TRUE(null_gauge_copy.resetIfNotLast());
  EXPECT_EQ(1, null_gauge.use_count());
  EXPECT_FALSE(null_gauge.resetIfNotLast());

  auto null_text = RefcountPtr<NullTextReadoutImpl>::make(symbol_table_);
  auto null_text_copy = null_text;
  EXPECT_TRUE(null_text_copy.resetIfNotLast());
  EXPECT_EQ(1, null_text.use_count());
  EXPECT_FALSE(null_text.resetIfNotLast());

  auto null_hist = RefcountPtr<NullHistogramImpl>::make(symbol_table_);
  auto null_hist_copy = null_hist;
  EXPECT_TRUE(null_hist_copy.resetIfNotLast());
  EXPECT_EQ(1, null_hist.use_count());
  EXPECT_FALSE(null_hist.resetIfNotLast());

  auto mock_counter = RefcountPtr<NiceMock<MockCounter>>::make();
  auto mock_counter_copy = mock_counter;
  EXPECT_TRUE(mock_counter_copy.resetIfNotLast());
  EXPECT_EQ(1, mock_counter.use_count());
  EXPECT_FALSE(mock_counter.resetIfNotLast());

  auto mock_hist = RefcountPtr<NiceMock<MockParentHistogram>>::make();
  auto mock_hist_copy = mock_hist;
  EXPECT_TRUE(mock_hist_copy.resetIfNotLast());
  EXPECT_EQ(1, mock_hist.use_count());
  EXPECT_FALSE(mock_hist.resetIfNotLast());
}

TEST_F(StoreSnapshotTest, StatSnapshotMoveAndEmptyRelease) {
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher, post(_)).Times(0);

  StatSnapshot<Counter> empty;
  EXPECT_EQ(0, empty.releaseOnMainThread(dispatcher));

  ScopeSharedPtr scope = makeStats(store_);
  StatSnapshot<Counter> moved_from(store_);
  StatSnapshot<Counter> moved_to(std::move(moved_from));
  EXPECT_THAT(moved_from.stats(), IsEmpty()); // NOLINT(bugprone-use-after-move)
  EXPECT_THAT(names(moved_to.stats()), ElementsAre("scope.counter"));

  StatSnapshot<Counter> assigned;
  assigned = std::move(moved_to);
  EXPECT_THAT(moved_to.stats(), IsEmpty()); // NOLINT(bugprone-use-after-move)
  EXPECT_THAT(names(assigned.stats()), ElementsAre("scope.counter"));

  EXPECT_EQ(0, assigned.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, assigned.releaseOnMainThread(dispatcher));
}

// Reusable barrier synchronizing worker threads and the main thread across test rounds.
class RoundBarrier {
public:
  explicit RoundBarrier(uint32_t count) : count_(count) {}

  void arriveAndWait() {
    absl::MutexLock lock(mutex_);
    const uint64_t gen = generation_;
    if (++arrived_ == count_) {
      arrived_ = 0;
      ++generation_;
    } else {
      auto advanced = [this, gen]()
                          ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) { return generation_ != gen; };
      mutex_.Await(absl::Condition(&advanced));
    }
  }

private:
  const uint32_t count_;
  absl::Mutex mutex_;
  uint32_t arrived_ ABSL_GUARDED_BY(mutex_){0};
  uint64_t generation_ ABSL_GUARDED_BY(mutex_){0};
};

// Worker threads take snapshots of all stat types while temporary scopes are live, wait for the
// main thread to remove each temporary scope so only the worker snapshots hold its stats, and then
// race `releaseOnMainThread()` concurrently while the main thread drains a real dispatcher.
// Guarantees concurrent `forEach*()`, `resetIfNotLast()`, and chunked main-thread posts run on
// every round under TSAN and ASAN.
TEST_F(StoreSnapshotTest, ThreadedReleaseOnMainThread) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();

  store_.rootScope()->counterFromString("root.c");
  store_.rootScope()->gaugeFromString("root.g", Gauge::ImportMode::Accumulate);
  store_.rootScope()->textReadoutFromString("root.t");
  store_.rootScope()->histogramFromString("root.h", Histogram::Unit::Unspecified);

  constexpr uint32_t kWorkers = 4;
  constexpr uint32_t kRounds = 40;
  constexpr uint32_t kStatsPerScope = 4;
  RoundBarrier barrier(kWorkers + 1);
  std::atomic<size_t> worker_rounds{0};
  std::atomic<size_t> posted_counters{0};
  std::atomic<size_t> posted_gauges{0};
  std::atomic<size_t> posted_histograms{0};
  std::atomic<size_t> posted_text_readouts{0};

  std::vector<Thread::ThreadPtr> workers;
  for (uint32_t i = 0; i < kWorkers; ++i) {
    workers.push_back(thread_factory.createThread([&]() {
      for (uint32_t round = 0; round < kRounds; ++round) {
        // Wait for the main thread to create this round's temporary scope.
        barrier.arriveAndWait();

        StatSnapshot<Counter> counters(store_);
        StatSnapshot<Gauge> gauges(store_);
        StatSnapshot<ParentHistogram> histograms(store_);
        StatSnapshot<TextReadout> text_readouts(store_);
        for (const Counter& c : counters.stats()) {
          EXPECT_LE(c.value(), 1U);
        }
        for (const Gauge& g : gauges.stats()) {
          EXPECT_LT(g.value(), kRounds);
        }
        for (const ParentHistogram& h : histograms.stats()) {
          EXPECT_EQ(Histogram::Unit::Unspecified, h.unit());
        }
        for (const TextReadout& t : text_readouts.stats()) {
          EXPECT_LE(t.value().size(), 1U);
        }

        // Hold snapshots until the main thread has dropped the temporary scope.
        barrier.arriveAndWait();
        barrier.arriveAndWait();

        posted_counters.fetch_add(counters.releaseOnMainThread(*dispatcher, /*chunk_size=*/2),
                                  std::memory_order_relaxed);
        posted_gauges.fetch_add(gauges.releaseOnMainThread(*dispatcher, /*chunk_size=*/2),
                                std::memory_order_relaxed);
        posted_histograms.fetch_add(histograms.releaseOnMainThread(*dispatcher, /*chunk_size=*/2),
                                    std::memory_order_relaxed);
        posted_text_readouts.fetch_add(
            text_readouts.releaseOnMainThread(*dispatcher, /*chunk_size=*/2),
            std::memory_order_relaxed);
        worker_rounds.fetch_add(1, std::memory_order_relaxed);

        // Wait for all workers to finish releasing before starting the next round.
        barrier.arriveAndWait();
      }
    }));
  }

  for (uint32_t round = 0; round < kRounds; ++round) {
    ScopeSharedPtr scope = store_.createScope(absl::StrCat("iter.", round));
    for (uint32_t j = 0; j < kStatsPerScope; ++j) {
      scope->counterFromString(absl::StrCat("c", j)).inc();
      scope->gaugeFromString(absl::StrCat("g", j), Gauge::ImportMode::Accumulate).set(round);
      scope->textReadoutFromString(absl::StrCat("t", j)).set("v");
      scope->histogramFromString(absl::StrCat("h", j), Histogram::Unit::Unspecified);
    }
    // Let workers snapshot concurrently while any remaining posts from the previous round run.
    barrier.arriveAndWait();
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);

    // Wait until every worker holds its snapshots, then remove the scope and release them to race.
    barrier.arriveAndWait();
    scope.reset();
    barrier.arriveAndWait();
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);

    barrier.arriveAndWait();
  }
  for (Thread::ThreadPtr& worker : workers) {
    worker->join();
  }
  // Drain all posted final releases and next-iteration continuations before `store_` and `alloc_`
  // are destroyed.
  dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(kWorkers * kRounds, worker_rounds.load());
  // Every temporary stat had its scope dropped while held only by the worker snapshots, so at
  // least one worker must have posted each one to the main thread.
  EXPECT_GE(posted_counters.load(), kRounds * kStatsPerScope);
  EXPECT_GE(posted_gauges.load(), kRounds * kStatsPerScope);
  EXPECT_GE(posted_histograms.load(), kRounds * kStatsPerScope);
  EXPECT_GE(posted_text_readouts.load(), kRounds * kStatsPerScope);
  EXPECT_THAT(counterNames(), ElementsAre("root.c"));
  EXPECT_EQ(1, TestUtil::gauges(store_).size());
  EXPECT_EQ(1, TestUtil::histograms(store_).size());
  EXPECT_EQ(1, TestUtil::textReadouts(store_).size());
}

// Releasing more than the default chunk size of potential last references splits deletion across
// multiple event-loop iterations, allowing the loop to poll and run ready timers between chunks.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadChunksLargeRelease) {
  class PollObserver : public Event::Evwatch::Observer {
  public:
    explicit PollObserver(std::function<size_t()> count_fn) : count_fn_(std::move(count_fn)) {}
    void onPrepare(MonotonicTime, std::optional<MonotonicTime::duration>) override {}
    void onCheck(MonotonicTime) override { counts_at_poll_.push_back(count_fn_()); }
    const std::vector<size_t>& countsAtPoll() const { return counts_at_poll_; }

  private:
    std::function<size_t()> count_fn_;
    std::vector<size_t> counts_at_poll_;
  };

  PollObserver poll_observer([this]() { return counterNames().size(); });
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  dispatcher->registerEvwatchObserver(poll_observer);

  constexpr size_t kNumCounters = 2500;
  ScopeSharedPtr scope = store_.createScope("bulk");
  for (size_t i = 0; i < kNumCounters; ++i) {
    scope->counterFromString(absl::StrCat("c", i));
  }
  StatSnapshot<Counter> snapshot(store_);
  scope.reset();

  size_t remaining_after_chunk1 = 0;
  bool timer_ran = false;
  size_t remaining_at_timer = 0;

  Event::TimerPtr interleaved_timer = dispatcher->createTimer([&]() {
    timer_ran = true;
    remaining_at_timer = counterNames().size();
  });

  // Start the release from inside the running event loop so chunk continuations compete with
  // subsequent poll cycles and timers just as in production.
  Event::TimerPtr trigger_timer = dispatcher->createTimer([&]() {
    EXPECT_EQ(kNumCounters, snapshot.releaseOnMainThread(*dispatcher));
    EXPECT_THAT(snapshot.stats(), IsEmpty());

    // Runs in the same post-callback batch immediately after chunk 1 (which releases 1000
    // counters), enabling a 0ms timer. If chunk 2 were chained via `post()`, chunks 2 and 3 would
    // run in the same iteration before the event loop polls again or fires expired timers, leaving
    // 0 counters for the timer and no poll cycles between chunks.
    dispatcher->post([&]() {
      remaining_after_chunk1 = counterNames().size();
      interleaved_timer->enableTimer(std::chrono::milliseconds(0));
    });
  });
  trigger_timer->enableTimer(std::chrono::milliseconds(0));

  dispatcher->run(Event::Dispatcher::RunType::Block);
  dispatcher->unregisterEvwatchObserver(poll_observer);

  EXPECT_EQ(1500, remaining_after_chunk1);
  // Iteration 1 polls with all 2500 counters before `trigger_timer` starts chunk 1; iterations 2
  // and 3 each poll between chunks with 1500 and 500 counters remaining.
  EXPECT_THAT(poll_observer.countsAtPoll(), ElementsAre(2500, 1500, 500));
  EXPECT_TRUE(timer_ran);
  // The 0ms timer runs on iteration 2 alongside chunk 2, strictly before chunk 3 finishes.
  EXPECT_GE(remaining_at_timer, 500U);
  EXPECT_LE(remaining_at_timer, 1500U);
  EXPECT_THAT(counterNames(), IsEmpty());
}

// Concurrent snapshot releases targeting the same dispatcher coalesce into one queue and share a
// single per-iteration chunk budget across snapshots and stat types.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadSharesBudgetAcrossSnapshots) {
  class PollObserver : public Event::Evwatch::Observer {
  public:
    explicit PollObserver(std::function<size_t()> count_fn) : count_fn_(std::move(count_fn)) {}
    void onPrepare(MonotonicTime, std::optional<MonotonicTime::duration>) override {}
    void onCheck(MonotonicTime) override { counts_at_poll_.push_back(count_fn_()); }
    const std::vector<size_t>& countsAtPoll() const { return counts_at_poll_; }

  private:
    std::function<size_t()> count_fn_;
    std::vector<size_t> counts_at_poll_;
  };

  auto live_count = [this]() {
    size_t count = 0;
    store_.forEachCounter(nullptr, [&count](Counter&) { ++count; });
    store_.forEachGauge(nullptr, [&count](Gauge&) { ++count; });
    return count;
  };
  PollObserver poll_observer(live_count);
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  dispatcher->registerEvwatchObserver(poll_observer);

  ScopeSharedPtr scope_a = store_.createScope("a");
  ScopeSharedPtr scope_b = store_.createScope("b");
  for (size_t i = 0; i < 3; ++i) {
    scope_a->counterFromString(absl::StrCat("c", i));
    scope_b->gaugeFromString(absl::StrCat("g", i), Gauge::ImportMode::Accumulate);
  }
  StatSnapshot<Counter> counter_snapshot(store_);
  StatSnapshot<Gauge> gauge_snapshot(store_);
  scope_a.reset();
  scope_b.reset();

  Event::TimerPtr trigger_timer = dispatcher->createTimer([&]() {
    EXPECT_EQ(3, counter_snapshot.releaseOnMainThread(*dispatcher, /*chunk_size=*/2));
    EXPECT_EQ(3, gauge_snapshot.releaseOnMainThread(*dispatcher, /*chunk_size=*/2));
  });
  trigger_timer->enableTimer(std::chrono::milliseconds(0));

  dispatcher->run(Event::Dispatcher::RunType::Block);
  dispatcher->unregisterEvwatchObserver(poll_observer);

  // With a shared per-iteration budget of 2 across both snapshots, 6 stats drain as 6 -> 4 -> 2 ->
  // 0 across 3 iterations rather than releasing 4 stats in iteration 1.
  EXPECT_THAT(poll_observer.countsAtPoll(), ElementsAre(6, 4, 2));
  EXPECT_EQ(0, live_count());
}

// Destroying a real dispatcher mid-drain after shutting down store threading frees remaining
// counters and histograms via `Evwatch::Observer` teardown without posting back to the closing
// dispatcher or leaking the pending continuation.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadDispatcherDestroyedMidDrain) {
  Api::ApiPtr api = Api::createApiForTest();
  NiceMock<ThreadLocal::MockInstance> tls;
  Allocator alloc(symbol_table_);
  ThreadLocalStoreImpl store(alloc);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  store.initializeThreading(*dispatcher, tls);

  ScopeSharedPtr scope = store.createScope("teardown");
  for (size_t i = 0; i < 5; ++i) {
    scope->counterFromString(absl::StrCat("c", i));
    scope->histogramFromString(absl::StrCat("h", i), Histogram::Unit::Unspecified);
  }
  StatSnapshot<Counter> counter_snapshot(store);
  StatSnapshot<ParentHistogram> histogram_snapshot(store);
  scope.reset();

  auto remaining_stats = [&store]() {
    size_t count = 0;
    store.forEachCounter(nullptr, [&count](Counter&) { ++count; });
    store.forEachHistogram(nullptr, [&count](ParentHistogram&) { ++count; });
    return count;
  };

  size_t remaining_after_chunk1 = 0;
  Event::TimerPtr trigger_timer = dispatcher->createTimer([&]() {
    EXPECT_EQ(5, counter_snapshot.releaseOnMainThread(*dispatcher, /*chunk_size=*/2));
    EXPECT_EQ(5, histogram_snapshot.releaseOnMainThread(*dispatcher, /*chunk_size=*/2));
    dispatcher->post([&]() {
      remaining_after_chunk1 = remaining_stats();
      dispatcher->exit();
    });
  });
  trigger_timer->enableTimer(std::chrono::milliseconds(0));

  dispatcher->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(8, remaining_after_chunk1);
  EXPECT_EQ(8, remaining_stats());

  // Shut down store threading before destroying the dispatcher, matching server shutdown order, so
  // pending histogram destructors do not post back to a dispatcher being torn down.
  tls.shutdownGlobalThreading();
  store.shutdownThreading();
  tls.shutdownThread();
  trigger_timer.reset();
  dispatcher.reset();
  EXPECT_EQ(0, remaining_stats());
  EXPECT_THAT(TestUtil::counters(store), IsEmpty());
  EXPECT_THAT(TestUtil::histograms(store), IsEmpty());
}

// Verifies chunk boundary counts (exact multiples do not schedule an empty trailing continuation),
// confirms that pending next-iteration continuations still coalesce subsequent off-main snapshot
// releases, and checks mid-drain `onClose()` cleanup.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadChunkBoundariesAndCoalescing) {
  NiceMock<Event::MockDispatcher> dispatcher;
  std::vector<Event::PostCb> posted;
  ON_CALL(dispatcher, post(_)).WillByDefault([&posted](Event::PostCb cb) {
    posted.push_back(std::move(cb));
  });

  // Exact multiple of chunk_size (4 counters, chunk_size = 2): 1 post + 1 next-iteration callback.
  {
    ScopeSharedPtr scope = store_.createScope("exact");
    for (size_t i = 0; i < 4; ++i) {
      scope->counterFromString(absl::StrCat("c", i));
    }
    StatSnapshot<Counter> snapshot(store_);
    scope.reset();
    EXPECT_EQ(4, snapshot.releaseOnMainThread(dispatcher, /*chunk_size=*/2));
    ASSERT_EQ(1, posted.size());

    testing::MockFunction<void()> destroy_cb;
    auto* schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher, &destroy_cb);
    EXPECT_CALL(*schedulable_cb, scheduleCallbackNextIteration());
    EXPECT_CALL(dispatcher, registerEvwatchObserver(_));
    EXPECT_CALL(dispatcher, unregisterEvwatchObserver(_));
    EXPECT_CALL(dispatcher, deferredDelete_(_));

    Event::PostCb chunk1 = std::move(posted.back());
    posted.pop_back();
    chunk1();
    EXPECT_EQ(2, counterNames().size());
    EXPECT_THAT(posted, IsEmpty());
    EXPECT_TRUE(schedulable_cb->enabled());

    schedulable_cb->invokeCallback();
    EXPECT_THAT(counterNames(), IsEmpty());
    EXPECT_FALSE(schedulable_cb->enabled());
    EXPECT_CALL(destroy_cb, Call());
    dispatcher.clearDeferredDeleteList();
  }

  // Non-multiple (5 counters, chunk_size = 2): 1 post + 2 next-iteration callbacks
  // (5 -> 3 -> 1 -> 0), and a snapshot taken and released while 3 counters wait in the pending
  // continuation posts nothing more.
  {
    ScopeSharedPtr scope = store_.createScope("rem");
    for (size_t i = 0; i < 5; ++i) {
      scope->counterFromString(absl::StrCat("c", i));
    }
    StatSnapshot<Counter> snapshot(store_);
    scope.reset();
    EXPECT_EQ(5, snapshot.releaseOnMainThread(dispatcher, /*chunk_size=*/2));
    ASSERT_EQ(1, posted.size());

    testing::MockFunction<void()> destroy_cb;
    auto* schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher, &destroy_cb);
    EXPECT_CALL(*schedulable_cb, scheduleCallbackNextIteration()).Times(2);
    EXPECT_CALL(dispatcher, registerEvwatchObserver(_));
    EXPECT_CALL(dispatcher, unregisterEvwatchObserver(_));
    EXPECT_CALL(dispatcher, deferredDelete_(_));

    Event::PostCb chunk1 = std::move(posted.back());
    posted.pop_back();
    chunk1();
    EXPECT_EQ(3, counterNames().size());
    EXPECT_THAT(posted, IsEmpty());
    EXPECT_TRUE(schedulable_cb->enabled());

    StatSnapshot<Counter> overlapping(store_);
    EXPECT_EQ(3, overlapping.stats().size());
    EXPECT_EQ(0, overlapping.releaseOnMainThread(dispatcher, /*chunk_size=*/2));
    EXPECT_THAT(posted, IsEmpty());

    schedulable_cb->invokeCallback();
    EXPECT_EQ(1, counterNames().size());
    EXPECT_TRUE(schedulable_cb->enabled());

    schedulable_cb->invokeCallback();
    EXPECT_THAT(counterNames(), IsEmpty());
    EXPECT_FALSE(schedulable_cb->enabled());
    EXPECT_CALL(destroy_cb, Call());
    dispatcher.clearDeferredDeleteList();
  }

  // Invoking `onClose()` mid-drain (as during dispatcher teardown) cancels the callback and frees
  // all remaining held stats cleanly.
  {
    ScopeSharedPtr scope = store_.createScope("close");
    for (size_t i = 0; i < 5; ++i) {
      scope->counterFromString(absl::StrCat("c", i));
    }
    StatSnapshot<Counter> snapshot(store_);
    scope.reset();
    EXPECT_EQ(5, snapshot.releaseOnMainThread(dispatcher, /*chunk_size=*/2));

    testing::MockFunction<void()> destroy_cb;
    auto* schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher, &destroy_cb);
    Event::Evwatch::Observer* observer = nullptr;
    EXPECT_CALL(*schedulable_cb, scheduleCallbackNextIteration());
    EXPECT_CALL(dispatcher, registerEvwatchObserver(_))
        .WillOnce([&observer](Event::Evwatch::Observer& obs) { observer = &obs; });

    Event::PostCb chunk1 = std::move(posted.back());
    posted.pop_back();
    chunk1();
    EXPECT_EQ(3, counterNames().size());
    ASSERT_NE(nullptr, observer);

    EXPECT_CALL(destroy_cb, Call());
    observer->onClose();
    EXPECT_THAT(counterNames(), IsEmpty());
  }

  // Destroying an unexecuted initial `post()` before `onPost()` runs frees all held stats and
  // cleans up the registry entry.
  {
    ScopeSharedPtr scope = store_.createScope("unexecuted");
    for (size_t i = 0; i < 3; ++i) {
      scope->counterFromString(absl::StrCat("c", i));
    }
    StatSnapshot<Counter> snapshot(store_);
    scope.reset();
    EXPECT_EQ(3, snapshot.releaseOnMainThread(dispatcher, /*chunk_size=*/2));
    ASSERT_EQ(1, posted.size());
    EXPECT_EQ(3, counterNames().size());

    posted.clear();
    EXPECT_THAT(counterNames(), IsEmpty());
  }

  // If a mock dispatcher allows `createSchedulableCallback()` to return null, remaining stats are
  // drained synchronously on the main thread rather than leaked.
  {
    NiceMock<Event::MockDispatcher> null_cb_dispatcher;
    null_cb_dispatcher.allow_null_callback_ = true;
    ScopeSharedPtr scope = store_.createScope("null_cb");
    for (size_t i = 0; i < 5; ++i) {
      scope->counterFromString(absl::StrCat("c", i));
    }
    StatSnapshot<Counter> snapshot(store_);
    scope.reset();
    EXPECT_EQ(5, snapshot.releaseOnMainThread(null_cb_dispatcher, /*chunk_size=*/2));
    EXPECT_THAT(counterNames(), IsEmpty());
  }
}

} // namespace
} // namespace Stats
} // namespace Envoy
