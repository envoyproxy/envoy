#include <algorithm>
#include <atomic>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "source/common/stats/allocator.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/store_snapshot.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/test_common/thread_factory_for_test.h"

#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {
namespace {

using testing::ElementsAre;
using testing::IsEmpty;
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

// Iterating a `RangeView` yields references, never owning pointers, and satisfies forward-iterator
// requirements for standard algorithms such as `std::find_if`.
static_assert(
    std::is_same_v<decltype(*std::declval<RangeView<Counter>::Iterator>()), const Counter&>);
static_assert(std::forward_iterator<RangeView<Counter>::Iterator>);

// A `RangeView` presents the stats of a vector of references in place, taking no references of its
// own.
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

  const std::string target_name = counters[1]->name();
  const auto found = std::find_if(view.begin(), view.end(), [&target_name](const Counter& c) {
    return c.name() == target_name;
  });
  ASSERT_NE(view.end(), found);
  EXPECT_EQ(counters[1].get(), &*found);

  RangeView<Counter>::Iterator iter = view.begin();
  EXPECT_EQ(counters[0].get(), &*iter++);
  EXPECT_EQ(counters[1].get(), &*iter);
  EXPECT_EQ(2, std::distance(view.begin(), view.end()));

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

// Destroying a snapshot on another thread drops its references there. A stat that only the snapshot
// still held is removed from the store right away, so later snapshots do not list it.
TEST_F(StoreSnapshotTest, StatSnapshotDestroyedOffMainThread) {
  Counter& root = store_.rootScope()->counterFromString("root");
  const uint32_t root_refs = root.use_count();
  ScopeSharedPtr scope = makeStats(store_);
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  absl::Notification scope_removed;
  absl::Notification snapshot_taken;
  Thread::ThreadPtr thread = thread_factory.createThread([&]() {
    {
      const StatSnapshot<Counter> snapshot(store_);
      snapshot_taken.Notify();
      scope_removed.WaitForNotification();
      EXPECT_THAT(names(snapshot.stats()), UnorderedElementsAre("root", "scope.counter"));
    }
    EXPECT_THAT(names(StatSnapshot<Counter>(store_).stats()), ElementsAre("root"));
  });
  snapshot_taken.WaitForNotification();
  scope.reset();
  scope_removed.Notify();
  thread->join();
  EXPECT_THAT(counterNames(), ElementsAre("root"));
  EXPECT_EQ(root_refs, root.use_count());
}

// Threads list the stats of a store over and over while the main thread creates and deletes their
// scopes. Meaningful primarily under TSAN and ASAN.
TEST_F(StoreSnapshotTest, ThreadedSnapshotsDuringScopeChurn) {
  constexpr uint32_t kThreads = 4;
  constexpr uint32_t kRounds = 200;
  Counter& root = store_.rootScope()->counterFromString("root");
  const uint32_t root_refs = root.use_count();
  std::atomic<bool> done{false};
  std::atomic<uint32_t> started{0};
  std::vector<Thread::ThreadPtr> threads;
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  for (uint32_t i = 0; i < kThreads; ++i) {
    threads.push_back(thread_factory.createThread([this, &done, &started]() {
      ++started;
      do {
        const StoreSnapshot snapshot(store_, /*include_text_readouts=*/true);
        for (const Counter& counter : snapshot.counters()) {
          EXPECT_FALSE(counter.name().empty());
        }
      } while (!done);
    }));
  }
  while (started < kThreads) {
    std::this_thread::yield();
  }
  for (uint32_t i = 0; i < kRounds; ++i) {
    makeStats(store_).reset();
  }
  done = true;
  for (Thread::ThreadPtr& thread : threads) {
    thread->join();
  }
  EXPECT_THAT(counterNames(), ElementsAre("root"));
  EXPECT_THAT(TestUtil::gauges(store_), IsEmpty());
  EXPECT_THAT(TestUtil::textReadouts(store_), IsEmpty());
  EXPECT_THAT(TestUtil::histograms(store_), IsEmpty());
  EXPECT_EQ(root_refs, root.use_count());
}

TEST_F(StoreSnapshotTest, StatSnapshotMove) {
  ScopeSharedPtr scope = makeStats(store_);
  StatSnapshot<Counter> empty;
  EXPECT_THAT(empty.stats(), IsEmpty());

  StatSnapshot<Counter> original(store_);
  const Counter& counter = original.stats().front();
  EXPECT_EQ(2, counter.use_count());
  StatSnapshot<Counter> moved(std::move(original));
  EXPECT_THAT(names(moved.stats()), ElementsAre("scope.counter"));
  EXPECT_EQ(2, counter.use_count());

  // Assigning over a snapshot drops the references it held.
  moved = StatSnapshot<Counter>();
  EXPECT_THAT(moved.stats(), IsEmpty());
  EXPECT_EQ(1, counter.use_count());
}

} // namespace
} // namespace Stats
} // namespace Envoy
