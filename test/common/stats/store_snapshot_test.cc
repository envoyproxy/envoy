#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "source/common/stats/allocator.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/store_snapshot.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/event/mocks.h"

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

template <class StatType> std::vector<std::string> names(StatRange<StatType> stats) {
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

// Iterating a `StatRange` yields references, never owning pointers.
static_assert(
    std::is_same_v<decltype(*std::declval<StatRange<Counter>::Iterator>()), const Counter&>);

// A `StatRange` presents the stats of a vector of references in place, taking no references of its
// own.
TEST_F(StoreSnapshotTest, StatRangeViewsStatsInPlace) {
  store_.rootScope()->counterFromString("a");
  store_.rootScope()->counterFromString("b");
  const std::vector<CounterSharedPtr> counters = TestUtil::counters(store_);
  ASSERT_EQ(2, counters.size());
  const uint32_t refs = counters[0]->use_count();

  const StatRange<Counter> range = counters;
  EXPECT_EQ(refs, counters[0]->use_count());
  EXPECT_FALSE(range.empty());
  EXPECT_EQ(2, range.size());
  EXPECT_EQ(counters[0].get(), &range.front());
  EXPECT_EQ(counters[1].get(), &range[1]);
  EXPECT_EQ(counters[0]->name(), range.begin()->name());

  std::vector<const Counter*> visited;
  for (const Counter& counter : range) {
    visited.push_back(&counter);
  }
  EXPECT_THAT(visited, ElementsAre(counters[0].get(), counters[1].get()));
  StatRange<Counter>::Iterator iter = range.begin();
  EXPECT_EQ(counters[0].get(), &*iter++);
  EXPECT_EQ(counters[1].get(), &*iter);
  EXPECT_EQ(range.end(), ++iter);

  EXPECT_TRUE(StatRange<Counter>().empty());
  EXPECT_EQ(StatRange<Counter>().begin(), StatRange<Counter>().end());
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
  StatSnapshot<ParentHistogram> histograms(store_);
  const Counter& counter = counters.stats().front();
  const ParentHistogram& histogram = histograms.stats().front();
  EXPECT_EQ(2, counter.use_count());
  EXPECT_EQ(2, histogram.use_count());

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher, post(_)).Times(0);
  EXPECT_EQ(0, counters.releaseOnMainThread(dispatcher));
  EXPECT_EQ(0, histograms.releaseOnMainThread(dispatcher));
  EXPECT_THAT(counters.stats(), IsEmpty());
  EXPECT_THAT(histograms.stats(), IsEmpty());
  EXPECT_EQ(1, counter.use_count());
  EXPECT_EQ(1, histogram.use_count());
}

// A reference that may be the last one to its stat is posted to the main thread, which keeps the
// stat alive until the post runs. Meanwhile no other reference to the stat is the last one, so the
// stat is posted only once, however many snapshots are released.
TEST_F(StoreSnapshotTest, ReleaseOnMainThreadPostsLastReferencesOnce) {
  store_.rootScope()->counterFromString("root");
  ScopeSharedPtr scope = makeStats(store_);
  StatSnapshot<Counter> first(store_);
  StatSnapshot<Counter> second(store_);
  scope.reset();

  NiceMock<Event::MockDispatcher> dispatcher;
  Event::PostCb posted;
  EXPECT_CALL(dispatcher, post(_)).WillOnce([&posted](Event::PostCb cb) {
    posted = std::move(cb);
  });
  // The second snapshot also holds the scope's counter, so the first one's reference is not the
  // last.
  EXPECT_EQ(0, first.releaseOnMainThread(dispatcher));
  // The second snapshot holds the last reference to the scope's counter, but not to the root one.
  EXPECT_EQ(1, second.releaseOnMainThread(dispatcher));
  ASSERT_NE(nullptr, posted);
  EXPECT_THAT(counterNames(), UnorderedElementsAre("root", "scope.counter"));

  // While the scope's counter waits in the post, a new snapshot still lists it, but releasing that
  // snapshot posts nothing more.
  StatSnapshot<Counter> third(store_);
  EXPECT_THAT(names(third.stats()), UnorderedElementsAre("root", "scope.counter"));
  EXPECT_EQ(0, third.releaseOnMainThread(dispatcher));

  // Running the post releases the scope's counter.
  posted();
  EXPECT_THAT(counterNames(), ElementsAre("root"));
}

} // namespace
} // namespace Stats
} // namespace Envoy
