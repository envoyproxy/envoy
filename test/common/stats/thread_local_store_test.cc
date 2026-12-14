#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>

#include "envoy/config/metrics/v3/stats.pb.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/sink.h"

#include "source/common/common/c_smart_ptr.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/memory/stats.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/stats/histogram_impl.h"
#include "source/common/stats/stats_matcher_impl.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/tag_producer_impl.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/common/stats/real_thread_test_base.h"
#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_split.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ElementsAre;
using testing::HasSubstr;
using testing::InSequence;
using testing::NiceMock;
using testing::Ref;
using testing::Return;
using testing::UnorderedElementsAre;
using testing::UnorderedElementsAreArray;

namespace Envoy {
namespace Stats {

const uint64_t MaxStatNameLength = 127;

class ThreadLocalStoreTestingPeer {
public:
  static size_t numCachedCounters(ThreadLocalStoreImpl& store) {
    size_t count = 0;
    for (const auto& [id, entry] : store.tlsCache().scope_cache_) {
      count += entry.counters_.size();
    }
    return count;
  }

  static TlsHistogramSharedPtr findTlsHistogram(ThreadLocalStoreImpl& store, StatName name) {
    for (const auto& entry : store.tlsCache().tls_histogram_cache_) {
      if (entry.second->statName() == name) {
        return entry.second;
      }
    }
    return nullptr;
  }

  // Calculates the number of TLS histograms across all threads. This requires
  // dispatching to all threads and blocking on their completion, and is exposed
  // as a testing peer to enable tests that ensure that TLS histograms don't
  // leak.
  //
  // Note that this must be called from the "main thread", which has different
  // implications for unit tests that use real threads vs mocks. The easiest way
  // to capture this in a general purpose helper is to use a callback to convey
  // the resultant sum.
  static void numTlsHistograms(ThreadLocalStoreImpl& thread_local_store_impl,
                               const std::function<void(uint32_t)>& num_tls_hist_cb) {
    auto num_tls_histograms = std::make_shared<std::atomic<uint32_t>>(0);
    thread_local_store_impl.tls_cache_->runOnAllThreads(
        [num_tls_histograms](OptRef<ThreadLocalStoreImpl::TlsCache> tls_cache) {
          *num_tls_histograms += tls_cache->tls_histogram_cache_.size();
        },
        [num_tls_hist_cb, num_tls_histograms]() { num_tls_hist_cb(*num_tls_histograms); });
  }

  // Whether released histograms are still queued for deferred deletion.
  static bool histogramDeletesPending(const ThreadLocalStoreImpl& store) {
    return !store.histogram_deleter_.empty();
  }
};

// Sets `envoy.restart_features.defer_stat_deletion` while in scope. `initializeThreading()` reads
// it, so construct this first.
class ScopedDeferStatDeletion {
public:
  explicit ScopedDeferStatDeletion(bool enabled = true) {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.defer_stat_deletion", enabled ? "true" : "false"}});
  }

private:
  TestScopedRuntime scoped_runtime_;
};

class StatsThreadLocalStoreTest : public testing::Test {
public:
  StatsThreadLocalStoreTest()
      : alloc_(symbol_table_), store_(std::make_unique<ThreadLocalStoreImpl>(alloc_)),
        scope_(*store_->rootScope()) {
    store_->addSink(sink_);
  }

  ~StatsThreadLocalStoreTest() override {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
    tls_.shutdownThread();
  }

  void resetStoreWithAlloc(Allocator& alloc) {
    store_ = std::make_unique<ThreadLocalStoreImpl>(alloc);
    store_->addSink(sink_);
  }

  uint32_t numTlsHistograms() {
    uint32_t num_tls_histograms;
    absl::Mutex mutex;
    bool done = false;
    ThreadLocalStoreTestingPeer::numTlsHistograms(
        *store_, [&mutex, &done, &num_tls_histograms](uint32_t num) {
          absl::MutexLock lock(mutex);
          num_tls_histograms = num;
          done = true;
        });
    absl::MutexLock lock(mutex);
    mutex.Await(absl::Condition(&done));
    return num_tls_histograms;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  SymbolTableImpl symbol_table_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Allocator alloc_;
  MockSink sink_;
  ThreadLocalStoreImplPtr store_;
  Scope& scope_;
};

class HistogramWrapper {
public:
  HistogramWrapper() : histogram_(hist_alloc()) {}

  ~HistogramWrapper() { hist_free(histogram_); }

  const histogram_t* getHistogram() { return histogram_; }

  void setHistogramValues(const std::vector<uint64_t>& values) {
    for (uint64_t value : values) {
      hist_insert_intscale(histogram_, value, 0, 1);
    }
  }

private:
  histogram_t* histogram_;
};

class HistogramTest : public testing::Test {
public:
  using Bucket = ParentHistogram::Bucket;
  using NameHistogramMap = std::map<std::string, ParentHistogramSharedPtr>;

  HistogramTest()
      : pool_(symbol_table_), alloc_(symbol_table_),
        store_(std::make_unique<ThreadLocalStoreImpl>(alloc_)), scope_(*store_->rootScope()) {
    store_->addSink(sink_);
    store_->initializeThreading(main_thread_dispatcher_, tls_);
  }

  ~HistogramTest() override {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
    tls_.shutdownThread();
  }

  NameHistogramMap makeHistogramMap(const std::vector<ParentHistogramSharedPtr>& hist_list) {
    NameHistogramMap name_histogram_map;
    for (const ParentHistogramSharedPtr& histogram : hist_list) {
      // Exclude the scope part of the name.
      const std::vector<std::string>& split_vector = absl::StrSplit(histogram->name(), '.');
      name_histogram_map.insert(std::make_pair(split_vector.back(), histogram));
    }
    return name_histogram_map;
  }

  /**
   * Validates that Histogram merge happens as desired and returns the processed histogram count
   * that can be asserted later.
   */
  uint64_t validateMerge() {
    bool merge_called = false;
    store_->mergeHistograms([&merge_called]() -> void { merge_called = true; });

    EXPECT_TRUE(merge_called);

    std::vector<ParentHistogramSharedPtr> histogram_list = store_->histograms();

    HistogramWrapper hist1_cumulative;
    HistogramWrapper hist2_cumulative;
    HistogramWrapper hist1_interval;
    HistogramWrapper hist2_interval;

    hist1_cumulative.setHistogramValues(h1_cumulative_values_);
    hist2_cumulative.setHistogramValues(h2_cumulative_values_);
    hist1_interval.setHistogramValues(h1_interval_values_);
    hist2_interval.setHistogramValues(h2_interval_values_);

    HistogramStatisticsImpl h1_cumulative_statistics(hist1_cumulative.getHistogram());
    HistogramStatisticsImpl h2_cumulative_statistics(hist2_cumulative.getHistogram());
    HistogramStatisticsImpl h1_interval_statistics(hist1_interval.getHistogram());
    HistogramStatisticsImpl h2_interval_statistics(hist2_interval.getHistogram());

    NameHistogramMap name_histogram_map = makeHistogramMap(histogram_list);
    const ParentHistogramSharedPtr& h1 = name_histogram_map["h1"];
    EXPECT_EQ(h1->cumulativeStatistics().quantileSummary(),
              h1_cumulative_statistics.quantileSummary());
    EXPECT_EQ(h1->intervalStatistics().quantileSummary(), h1_interval_statistics.quantileSummary());
    EXPECT_EQ(h1->cumulativeStatistics().bucketSummary(), h1_cumulative_statistics.bucketSummary());
    EXPECT_EQ(h1->intervalStatistics().bucketSummary(), h1_interval_statistics.bucketSummary());

    if (histogram_list.size() > 1) {
      const ParentHistogramSharedPtr& h2 = name_histogram_map["h2"];
      EXPECT_EQ(h2->cumulativeStatistics().quantileSummary(),
                h2_cumulative_statistics.quantileSummary());
      EXPECT_EQ(h2->intervalStatistics().quantileSummary(),
                h2_interval_statistics.quantileSummary());
      EXPECT_EQ(h2->cumulativeStatistics().bucketSummary(),
                h2_cumulative_statistics.bucketSummary());
      EXPECT_EQ(h2->intervalStatistics().bucketSummary(), h2_interval_statistics.bucketSummary());
    }

    h1_interval_values_.clear();
    h2_interval_values_.clear();

    return histogram_list.size();
  }

  void expectCallAndAccumulate(Histogram& histogram, uint64_t record_value) {
    EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), record_value, _));
    histogram.recordValue(record_value);

    if (histogram.name() == "h1") {
      h1_cumulative_values_.push_back(record_value);
      h1_interval_values_.push_back(record_value);
    } else {
      h2_cumulative_values_.push_back(record_value);
      h2_interval_values_.push_back(record_value);
    }
  }

  TestUtil::TestSinkPredicates& testSinkPredicatesOrDie() {
    auto predicates = dynamic_cast<TestUtil::TestSinkPredicates*>(store_->sinkPredicates().ptr());
    ASSERT(predicates != nullptr);
    return *predicates;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  SymbolTableImpl symbol_table_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  StatNamePool pool_;
  Allocator alloc_;
  MockSink sink_;
  ThreadLocalStoreImplPtr store_;
  Scope& scope_;
  InSequence s;
  std::vector<uint64_t> h1_cumulative_values_, h2_cumulative_values_, h1_interval_values_,
      h2_interval_values_;
};

// setUseExplicitTags() can be enabled at any time, even after scopes have been created in legacy
// mode. Such scopes have no prefix_tags_ and fall back to use the full prefix as the prefix of
// stats.
TEST_F(StatsThreadLocalStoreTest, SetUseExplicitTagsWithPreExistingLegacyScope) {
  ScopeSharedPtr legacy_scope = store_->rootScope()->createScope("cluster.foo");

  store_->setUseExplicitTags(true);
  EXPECT_TRUE(store_->useExplicitTags());

  Counter& c = legacy_scope->counterFromString("rq");
  EXPECT_EQ("cluster.foo.rq", c.name());
}

TEST_F(StatsThreadLocalStoreTest, NoTls) {
  InSequence s;

  Counter& c1 = scope_.counterFromString("c1");
  EXPECT_EQ(&c1, &scope_.counterFromString("c1"));
  StatNameManagedStorage c1_name("c1", symbol_table_);
  c1.add(100);

  auto found_counter = scope_.findCounter(c1_name.statName());
  ASSERT_TRUE(found_counter.has_value());
  EXPECT_EQ(&c1, &found_counter.ref());
  EXPECT_EQ(100, found_counter->value());
  c1.add(100);
  EXPECT_EQ(200, found_counter->value());

  Gauge& g1 = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&g1, &scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate));
  StatNameManagedStorage g1_name("g1", symbol_table_);
  g1.set(100);

  auto found_gauge = scope_.findGauge(g1_name.statName());
  ASSERT_TRUE(found_gauge.has_value());
  EXPECT_EQ(&g1, &found_gauge.ref());
  EXPECT_EQ(100, found_gauge->value());
  g1.set(0);
  EXPECT_EQ(0, found_gauge->value());

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  EXPECT_EQ(&h1, &scope_.histogramFromString("h1", Histogram::Unit::Unspecified));
  StatNameManagedStorage h1_name("h1", symbol_table_);

  auto found_histogram = scope_.findHistogram(h1_name.statName());
  ASSERT_TRUE(found_histogram.has_value());
  EXPECT_EQ(&h1, &found_histogram.ref());
  TextReadout& t1 = scope_.textReadoutFromString("t1");
  EXPECT_EQ(&t1, &scope_.textReadoutFromString("t1"));

  auto found_text_readout = scope_.findTextReadout(t1.statName());
  ASSERT_TRUE(found_text_readout.has_value());
  EXPECT_EQ(&t1, &found_text_readout.ref());
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  store_->deliverHistogramToSinks(h1, 100);

  EXPECT_EQ(1UL, store_->counters().size());
  EXPECT_EQ(&c1, TestUtility::findCounter(*store_, "c1").get());
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c1").use_count());
  EXPECT_EQ(1UL, store_->gauges().size());
  EXPECT_EQ(&g1, store_->gauges().front().get()); // front() ok when size()==1
  EXPECT_EQ(2L, store_->gauges().front().use_count());
  EXPECT_EQ(1UL, store_->textReadouts().size());
  EXPECT_EQ(&t1, store_->textReadouts().front().get()); // front() ok when size()==1
  EXPECT_EQ(2L, store_->textReadouts().front().use_count());

  store_->shutdownThreading();
}

TEST_F(StatsThreadLocalStoreTest, Tls) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  Counter& c1 = scope_.counterFromString("c1");
  EXPECT_EQ(&c1, &scope_.counterFromString("c1"));
  StatNameManagedStorage c1_name("c1", symbol_table_);
  c1.add(100);
  auto found_counter = scope_.findCounter(c1_name.statName());
  ASSERT_TRUE(found_counter.has_value());
  EXPECT_EQ(&c1, &found_counter.ref());
  EXPECT_EQ(100, found_counter->value());
  c1.add(100);
  EXPECT_EQ(200, found_counter->value());

  Gauge& g1 = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&g1, &scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate));
  StatNameManagedStorage g1_name("g1", symbol_table_);
  g1.set(100);
  auto found_gauge = scope_.findGauge(g1_name.statName());
  ASSERT_TRUE(found_gauge.has_value());
  EXPECT_EQ(&g1, &found_gauge.ref());
  EXPECT_EQ(100, found_gauge->value());
  g1.set(0);
  EXPECT_EQ(0, found_gauge->value());

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  EXPECT_EQ(&h1, &scope_.histogramFromString("h1", Histogram::Unit::Unspecified));
  StatNameManagedStorage h1_name("h1", symbol_table_);
  auto found_histogram = scope_.findHistogram(h1_name.statName());
  ASSERT_TRUE(found_histogram.has_value());
  EXPECT_EQ(&h1, &found_histogram.ref());

  TextReadout& t1 = scope_.textReadoutFromString("t1");
  EXPECT_EQ(&t1, &scope_.textReadoutFromString("t1"));

  EXPECT_EQ(1UL, store_->counters().size());

  EXPECT_EQ(&c1, TestUtility::findCounter(*store_, "c1").get());
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c1").use_count());
  EXPECT_EQ(1UL, store_->gauges().size());
  EXPECT_EQ(&g1, store_->gauges().front().get()); // front() ok when size()==1
  EXPECT_EQ(2L, store_->gauges().front().use_count());
  EXPECT_EQ(1UL, store_->textReadouts().size());
  EXPECT_EQ(&t1, store_->textReadouts().front().get()); // front() ok when size()==1
  EXPECT_EQ(2UL, store_->textReadouts().front().use_count());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();

  EXPECT_EQ(1UL, store_->counters().size());
  EXPECT_EQ(&c1, TestUtility::findCounter(*store_, "c1").get());
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c1").use_count());
  EXPECT_EQ(1UL, store_->gauges().size());
  EXPECT_EQ(&g1, store_->gauges().front().get()); // front() ok when size()==1
  EXPECT_EQ(2L, store_->gauges().front().use_count());
  EXPECT_EQ(1UL, store_->textReadouts().size());
  EXPECT_EQ(&t1, store_->textReadouts().front().get()); // front() ok when size()==1
  EXPECT_EQ(2L, store_->textReadouts().front().use_count());
}

// counterFromMergedStatName/gaugeFromMergedStatName honor fully-resolved components on the
// legacy scope: the flat name is the cache key, and the supplied tag metadata is retained
// rather than re-derived from the name. Without tags they fall back to name-derived creation.
TEST_F(StatsThreadLocalStoreTest, MergedStatNameHonorsSuppliedTags) {
  StatNamePool pool(symbol_table_);
  const StatNameTagVector tags{{pool.add("source"), pool.add("svc-a")}};
  Counter& counter =
      scope_.counterFromMergedStatName(pool.add("custom.requests_total.source.svc-a"),
                                       pool.add("custom.requests_total"), StatNameTagSpan(tags));
  EXPECT_EQ("custom.requests_total.source.svc-a", counter.name());
  EXPECT_EQ("custom.requests_total", counter.tagExtractedName());
  ASSERT_EQ(1, counter.tags().size());
  EXPECT_EQ("source", counter.tags()[0].name_);
  EXPECT_EQ("svc-a", counter.tags()[0].value_);
  // Merged re-creation counts as programmatic tags, so a subsequent hot restart (this process
  // becoming the parent) still exports the tag metadata.
  EXPECT_TRUE(counter.noTagExtraction());

  Gauge& gauge = scope_.gaugeFromMergedStatName(pool.add("custom.active.source.svc-a"),
                                                pool.add("custom.active"), StatNameTagSpan(tags),
                                                Gauge::ImportMode::Accumulate);
  EXPECT_EQ("custom.active.source.svc-a", gauge.name());
  EXPECT_EQ("custom.active", gauge.tagExtractedName());
  ASSERT_EQ(1, gauge.tags().size());
  EXPECT_TRUE(gauge.noTagExtraction());

  // A caller creating the same stat with programmatic tags resolves to the same object: the
  // flat names (cache keys) match.
  const StatNameTagVector tags2{{pool.add("source"), pool.add("svc-a")}};
  Counter& tagged = scope_.counterFromStatNameWithTags(pool.add("custom.requests_total"), tags2);
  EXPECT_EQ(&tagged, &counter);

  // Without tags, creation falls back to the name-derived path keyed by the flat name.
  Counter& untagged = scope_.counterFromMergedStatName(pool.add("plain.counter"),
                                                       pool.add("plain.counter"), std::nullopt);
  EXPECT_EQ("plain.counter", untagged.name());
  EXPECT_TRUE(untagged.tags().empty());
  EXPECT_FALSE(untagged.noTagExtraction());
  Gauge& untagged_gauge =
      scope_.gaugeFromMergedStatName(pool.add("plain.gauge"), pool.add("plain.gauge"), std::nullopt,
                                     Gauge::ImportMode::Accumulate);
  EXPECT_EQ("plain.gauge", untagged_gauge.name());
  EXPECT_TRUE(untagged_gauge.tags().empty());
  EXPECT_FALSE(untagged_gauge.noTagExtraction());
}

TEST_F(StatsThreadLocalStoreTest, BasicScope) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope1 = store_->createScope("scope1.");
  Counter& c1 = scope_.counterFromString("c1");
  Counter& c2 = scope1->counterFromString("c2");
  EXPECT_EQ("c1", c1.name());
  EXPECT_EQ("scope1.c2", c2.name());
  StatNameManagedStorage c1_name("c1", symbol_table_);
  auto found_counter = scope_.findCounter(c1_name.statName());
  ASSERT_TRUE(found_counter.has_value());
  EXPECT_EQ(&c1, &found_counter.ref());
  StatNameManagedStorage c2_name("scope1.c2", symbol_table_);
  auto found_counter2 = scope1->findCounter(c2_name.statName());
  ASSERT_TRUE(found_counter2.has_value());
  EXPECT_EQ(&c2, &found_counter2.ref());

  Gauge& g1 = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  Gauge& g2 = scope1->gaugeFromString("g2", Gauge::ImportMode::Accumulate);
  EXPECT_EQ("g1", g1.name());
  EXPECT_EQ("scope1.g2", g2.name());
  StatNameManagedStorage g1_name("g1", symbol_table_);
  auto found_gauge = scope_.findGauge(g1_name.statName());
  ASSERT_TRUE(found_gauge.has_value());
  EXPECT_EQ(&g1, &found_gauge.ref());
  StatNameManagedStorage g2_name("scope1.g2", symbol_table_);
  auto found_gauge2 = scope1->findGauge(g2_name.statName());
  ASSERT_TRUE(found_gauge2.has_value());
  EXPECT_EQ(&g2, &found_gauge2.ref());

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope1->histogramFromString("h2", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("scope1.h2", h2.name());
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  h1.recordValue(100);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 200, _));
  h2.recordValue(200);
  StatNameManagedStorage h1_name("h1", symbol_table_);
  auto found_histogram = scope_.findHistogram(h1_name.statName());
  ASSERT_TRUE(found_histogram.has_value());
  EXPECT_EQ(&h1, &found_histogram.ref());
  StatNameManagedStorage h2_name("scope1.h2", symbol_table_);
  auto found_histogram2 = scope1->findHistogram(h2_name.statName());
  ASSERT_TRUE(found_histogram2.has_value());
  EXPECT_EQ(&h2, &found_histogram2.ref());

  TextReadout& t1 = scope_.textReadoutFromString("t1");
  TextReadout& t2 = scope1->textReadoutFromString("t2");
  EXPECT_EQ("t1", t1.name());
  EXPECT_EQ("scope1.t2", t2.name());

  StatNameManagedStorage tag_key("a", symbol_table_);
  StatNameManagedStorage tag_value("b", symbol_table_);
  StatNameTagVector tags{{StatName(tag_key.statName()), StatName(tag_value.statName())}};

  const TagVector expectedTags = {Tag{"a", "b"}};

  {
    StatNameManagedStorage storage("c3", symbol_table_);
    Counter& counter =
        scope1->counterFromTaggedName(StatName(storage.statName()), StatNameTagSpan(tags), {});
    EXPECT_EQ(expectedTags, counter.tags());
    EXPECT_EQ(&counter, &scope1->counterFromTaggedName(StatName(storage.statName()),
                                                       StatNameTagSpan(tags), {}));
  }
  {
    StatNameManagedStorage storage("g3", symbol_table_);
    Gauge& gauge = scope1->gaugeFromTaggedName(StatName(storage.statName()), StatNameTagSpan(tags),
                                               {}, Gauge::ImportMode::Accumulate);
    EXPECT_EQ(expectedTags, gauge.tags());
    EXPECT_EQ(&gauge,
              &scope1->gaugeFromTaggedName(StatName(storage.statName()), StatNameTagSpan(tags), {},
                                           Gauge::ImportMode::Accumulate));
  }
  {
    StatNameManagedStorage storage("h3", symbol_table_);
    Histogram& histogram = scope1->histogramFromTaggedName(
        StatName(storage.statName()), StatNameTagSpan(tags), {}, Histogram::Unit::Unspecified);
    EXPECT_EQ(expectedTags, histogram.tags());
    EXPECT_EQ(&histogram,
              &scope1->histogramFromTaggedName(StatName(storage.statName()), StatNameTagSpan(tags),
                                               {}, Histogram::Unit::Unspecified));
  }

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  store_->deliverHistogramToSinks(h1, 100);
  store_->deliverHistogramToSinks(h2, 200);
  scope1.reset();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, HistogramScopeOverlap) {
  InSequence s;
  // A real main dispatcher, run only by this thread, runs the scope cleanup and clears released
  // histograms from the TLS caches, which with deferred stat deletion happens as it deletes them.
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  store_->initializeThreading(*main_dispatcher, tls_);

  // Creating two scopes with the same name gets you two distinct scope objects.
  ScopeSharedPtr scope1 = store_->createScope("scope.");
  ScopeSharedPtr scope2 = store_->createScope("scope.");
  EXPECT_NE(scope1, scope2);

  EXPECT_EQ(0, store_->histograms().size());
  EXPECT_EQ(0, numTlsHistograms());

  // However, stats created in the two same-named scopes will be the same objects.
  Counter& counter = scope1->counterFromString("counter");
  EXPECT_EQ(&counter, &scope2->counterFromString("counter"));
  Gauge& gauge = scope1->gaugeFromString("gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&gauge, &scope2->gaugeFromString("gauge", Gauge::ImportMode::Accumulate));
  TextReadout& text_readout = scope1->textReadoutFromString("tr");
  EXPECT_EQ(&text_readout, &scope2->textReadoutFromString("tr"));
  Histogram& histogram = scope1->histogramFromString("histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(&histogram, &scope2->histogramFromString("histogram", Histogram::Unit::Unspecified));

  // The histogram was created in scope1, which can now be destroyed. But the
  // histogram is kept alive by scope2.
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 100, _));
  histogram.recordValue(100);
  EXPECT_EQ(1, store_->histograms().size());
  EXPECT_EQ(1, numTlsHistograms());
  scope1.reset();
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(1, store_->histograms().size());
  EXPECT_EQ(1, numTlsHistograms());
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 200, _));
  histogram.recordValue(200);
  EXPECT_EQ(&histogram, &scope2->histogramFromString("histogram", Histogram::Unit::Unspecified));
  scope2.reset();
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(0, store_->histograms().size());
  EXPECT_EQ(0, numTlsHistograms());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();

  scope_.histogramFromString("histogram_after_shutdown", Histogram::Unit::Unspecified);

  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, StatsNumLimitsWithEviction) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope = store_->createScope("scope.", true, {1, 1, 1});
  EXPECT_EQ(0, TestUtility::findCounter(*store_, "server.stats_overflow.counter")->value());
  EXPECT_EQ(0, TestUtility::findCounter(*store_, "server.stats_overflow.gauge")->value());
  EXPECT_EQ(0, TestUtility::findCounter(*store_, "server.stats_overflow.histogram")->value());

  {
    Counter& c1 = scope->counterFromString("c1");
    EXPECT_EQ("scope.c1", c1.name());
    Counter& c2 = scope->counterFromString("c2");
    EXPECT_EQ(&c2, &store_->nullCounter());
    EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.counter")->value());

    Gauge& g1 = scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate);
    EXPECT_EQ("scope.g1", g1.name());
    Gauge& g2 = scope->gaugeFromString("g2", Gauge::ImportMode::Accumulate);
    EXPECT_EQ(&g2, &store_->nullGauge());
    EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.gauge")->value());

    Histogram& h1 = scope->histogramFromString("h1", Histogram::Unit::Unspecified);
    EXPECT_EQ("scope.h1", h1.name());
    Histogram& h2 = scope->histogramFromString("h2", Histogram::Unit::Unspecified);
    EXPECT_EQ("", h2.name());
    EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.histogram")->value());

    // c1, g1, h1 are used.
    c1.inc();
    g1.set(1);
    EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
    h1.recordValue(1);
    store_->mergeHistograms([]() -> void {});

    // First eviction marks stats as unused.
    g1.sub(1); // Make value 0 so it can be marked unused
    store_->evictUnused();
    EXPECT_FALSE(c1.used());
    EXPECT_FALSE(g1.used());
    EXPECT_FALSE(h1.used());
  }

  // Second eviction removes stats.
  EXPECT_CALL(tls_, runOnAllThreads(_, _)).Times(testing::AtLeast(1));
  store_->evictUnused();

  // After eviction, we should be able to create new stats.
  Counter& c3 = scope->counterFromString("c3");
  EXPECT_EQ("scope.c3", c3.name());
  EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.counter")->value());
  Counter& c4 = scope->counterFromString("c4");
  EXPECT_EQ(&c4, &store_->nullCounter());
  EXPECT_EQ(2, TestUtility::findCounter(*store_, "server.stats_overflow.counter")->value());

  Gauge& g3 = scope->gaugeFromString("g3", Gauge::ImportMode::Accumulate);
  EXPECT_EQ("scope.g3", g3.name());
  EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.gauge")->value());
  Gauge& g4 = scope->gaugeFromString("g4", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&g4, &store_->nullGauge());
  EXPECT_EQ(2, TestUtility::findCounter(*store_, "server.stats_overflow.gauge")->value());

  Histogram& h3 = scope->histogramFromString("h3", Histogram::Unit::Unspecified);
  EXPECT_EQ("scope.h3", h3.name());
  EXPECT_EQ(1, TestUtility::findCounter(*store_, "server.stats_overflow.histogram")->value());
  Histogram& h4 = scope->histogramFromString("h4", Histogram::Unit::Unspecified);
  EXPECT_EQ("", h4.name());
  EXPECT_EQ(2, TestUtility::findCounter(*store_, "server.stats_overflow.histogram")->value());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, ForEach) {
  auto collect_scopes = [this]() -> std::vector<std::string> {
    std::vector<std::string> names;
    store_->forEachScope([](size_t) {},
                         [&names](const Scope& scope) {
                           names.push_back(scope.constSymbolTable().toString(scope.prefix()));
                         });
    return names;
  };
  auto collect_counters = [this]() -> std::vector<std::string> {
    std::vector<std::string> names;
    store_->forEachCounter([](size_t) {},
                           [&names](Counter& counter) { names.push_back(counter.name()); });
    return names;
  };
  auto collect_gauges = [this]() -> std::vector<std::string> {
    std::vector<std::string> names;
    store_->forEachGauge([](size_t) {}, [&names](Gauge& gauge) { names.push_back(gauge.name()); });
    return names;
  };
  auto collect_text_readouts = [this]() -> std::vector<std::string> {
    std::vector<std::string> names;
    store_->forEachTextReadout(
        [](size_t) {},
        [&names](TextReadout& text_readout) { names.push_back(text_readout.name()); });
    return names;
  };

  // TODO(pradeepcrao): add tests for histograms when forEachHistogram is added

  const std::vector<std::string> empty;

  EXPECT_THAT(collect_scopes(), UnorderedElementsAreArray({""}));
  EXPECT_THAT(collect_counters(), UnorderedElementsAreArray(empty));
  EXPECT_THAT(collect_gauges(), UnorderedElementsAreArray(empty));
  EXPECT_THAT(collect_text_readouts(), UnorderedElementsAreArray(empty));

  ScopeSharedPtr scope1 = store_->createScope("scope1");
  scope1->counterFromString("counter1");
  scope1->gaugeFromString("gauge1", Gauge::ImportMode::Accumulate);
  scope1->textReadoutFromString("tr1");
  ScopeSharedPtr scope2 = scope1->createScope("scope2");
  scope2->counterFromString("counter2");
  scope2->gaugeFromString("gauge2", Gauge::ImportMode::Accumulate);
  scope2->textReadoutFromString("tr2");
  ScopeSharedPtr scope3 = store_->createScope("scope3");
  EXPECT_THAT(collect_scopes(),
              UnorderedElementsAreArray({"", "scope1", "scope1.scope2", "scope3"}));
  EXPECT_THAT(collect_counters(),
              UnorderedElementsAreArray({"scope1.counter1", "scope1.scope2.counter2"}));
  EXPECT_THAT(collect_gauges(),
              UnorderedElementsAreArray({"scope1.gauge1", "scope1.scope2.gauge2"}));
  EXPECT_THAT(collect_text_readouts(),
              UnorderedElementsAreArray({"scope1.tr1", "scope1.scope2.tr2"}));
}

// Validate that we sanitize away bad characters in the stats prefix.
TEST_F(StatsThreadLocalStoreTest, SanitizePrefix) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope1 = store_->createScope(std::string("scope1:\0:foo.", 13));
  Counter& c1 = scope1->counterFromString("c1");
  EXPECT_EQ("scope1___foo.c1", c1.name());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, ConstSymtabAccessor) {
  ScopeSharedPtr scope = store_->createScope("scope.");
  const Scope& cscope = *scope;
  const SymbolTable& const_symbol_table = cscope.constSymbolTable();
  SymbolTable& symbol_table = scope->symbolTable();
  EXPECT_EQ(&const_symbol_table, &symbol_table);
}

TEST_F(StatsThreadLocalStoreTest, ScopeDelete) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope1 = store_->createScope("scope1.");
  scope1->counterFromString("c1");
  EXPECT_EQ(1UL, store_->counters().size());
  CounterSharedPtr c1 = TestUtility::findCounter(*store_, "scope1.c1");
  EXPECT_EQ("scope1.c1", c1->name());

  EXPECT_CALL(main_thread_dispatcher_, post(_));
  EXPECT_CALL(tls_, runOnAllThreads(_, _)).Times(testing::AtLeast(1));
  scope1.reset();
  // The counter is gone from all scopes, but is still held in the local
  // variable c1. Hence, it will not be removed from the allocator or store.
  EXPECT_EQ(1UL, store_->counters().size());

  EXPECT_EQ(1L, c1.use_count());
  if (alloc_.deferredDeleteActive()) {
    // The counter is queued for deletion on the main thread, which `enqueue()` posts to.
    EXPECT_CALL(main_thread_dispatcher_, post(_));
  }
  c1.reset();
  // Removing the counter from the local variable, should now remove it from the
  // allocator.
  EXPECT_EQ(0UL, store_->counters().size());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, CleanupCallback) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  bool called = false;
  {
    ScopeSharedPtr scope = store_->createScope("scope.");
    scope->setCleanupCallback([&called]() { called = true; });
  }
  EXPECT_TRUE(called);

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, EvictionGenerationWithoutThreading) {
  EXPECT_EQ(0, store_->evictionGeneration());
  store_->evictUnused();
  EXPECT_EQ(0, store_->evictionGeneration());
  store_->shutdownThreading();
  EXPECT_EQ(std::numeric_limits<uint64_t>::max(), store_->evictionGeneration());
}

TEST_F(StatsThreadLocalStoreTest, EvictionGenerationBeforeTlsInitialization) {
  tls_.defer_data_ = true;
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  EXPECT_EQ(0, store_->evictionGeneration());
  tls_.call();
  EXPECT_EQ(0, store_->evictionGeneration());
}

TEST_F(StatsThreadLocalStoreTest, EvictionGeneration) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  EXPECT_EQ(0, store_->evictionGeneration());
  ScopeSharedPtr scope = store_->createScope("scope.", true);
  scope->counterFromString("counter").add(7);

  // Marking a used metric unused does not clear any cache entries.
  store_->evictUnused();
  EXPECT_EQ(0, store_->evictionGeneration());
  store_->evictUnused();
  EXPECT_EQ(1, store_->evictionGeneration());
  EXPECT_TRUE(store_->counters().empty());

  store_->evictUnused();
  EXPECT_EQ(1, store_->evictionGeneration());
  EXPECT_EQ(0, scope->counterFromString("counter").value());
  store_->evictUnused();
  EXPECT_EQ(2, store_->evictionGeneration());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  // Shutdown must not move the generation back to a value seen earlier, such as zero.
  EXPECT_EQ(std::numeric_limits<uint64_t>::max(), store_->evictionGeneration());
  tls_.shutdownThread();
  EXPECT_EQ(std::numeric_limits<uint64_t>::max(), store_->evictionGeneration());
}

class StatsEvictionGenerationThreadTest : public ThreadLocalRealThreadsMixin, public testing::Test {
public:
  StatsEvictionGenerationThreadTest() : ThreadLocalRealThreadsMixin(2) {}
};

TEST_F(StatsEvictionGenerationThreadTest, AdvancesBeforeMetricsAreReleased) {
  ScopeSharedPtr scope = store_->createScope("evictable.", true);
  Counter* counter = nullptr;
  runOnMainBlocking([&]() {
    counter = &scope->counterFromString("counter");
    counter->add(7);
    EXPECT_EQ(0, store_->evictionGeneration());
  });
  runOnAllWorkersBlocking([&]() {
    EXPECT_EQ(counter, &scope->counterFromString("counter"));
    EXPECT_EQ(0, store_->evictionGeneration());
  });

  runOnMainBlocking([&]() {
    store_->evictUnused();
    EXPECT_EQ(0, store_->evictionGeneration());
  });
  runOnAllWorkersBlocking([&]() { EXPECT_EQ(0, store_->evictionGeneration()); });

  runOnMainBlocking([&]() {
    store_->evictUnused();
    EXPECT_EQ(1, store_->evictionGeneration());
    // Block the main dispatcher until all worker checks finish. The eviction completion cannot
    // release its owning references while this callback is running. Workers only hold raw pointers.
    runOnAllWorkersBlocking([&]() {
      EXPECT_EQ(1, store_->evictionGeneration());
      EXPECT_EQ(0, ThreadLocalStoreTestingPeer::numCachedCounters(*store_));
      EXPECT_EQ(7, counter->value());
      EXPECT_EQ(1, counter->use_count());
    });
  });
  mainDispatchBlock();
  EXPECT_TRUE(store_->counters().empty());

  // With the evicted counter destroyed, every thread must resolve a new, zero-valued counter.
  runOnAllWorkersBlocking([&]() {
    EXPECT_EQ(1, store_->evictionGeneration());
    EXPECT_EQ(0, scope->counterFromString("counter").value());
  });
  runOnMainBlocking([&]() {
    EXPECT_EQ(0, scope->counterFromString("counter").value());
    store_->evictUnused();
    EXPECT_EQ(2, store_->evictionGeneration());
  });
  runOnAllWorkersBlocking([&]() { EXPECT_EQ(2, store_->evictionGeneration()); });
  mainDispatchBlock();
  runOnMainBlocking([&]() {
    store_->evictUnused();
    EXPECT_EQ(2, store_->evictionGeneration());
  });
  runOnAllWorkersBlocking([&]() { EXPECT_EQ(2, store_->evictionGeneration()); });
  runOnMainBlocking([&]() { scope.reset(); });
  shutdownThreading();
  runOnAllWorkersBlocking(
      [&]() { EXPECT_EQ(std::numeric_limits<uint64_t>::max(), store_->evictionGeneration()); });
}

TEST_F(StatsThreadLocalStoreTest, Eviction) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope = store_->createScope("scope.", true);
  ScopeSharedPtr scope1 = store_->createScope("scope.", true);
  // References will become invalid, so we create a lexical scope.
  {
    Counter& c1 = scope->counterFromString("c1");
    EXPECT_EQ(&c1, &scope1->counterFromString("c1"));
    c1.add(1);
    EXPECT_TRUE(c1.used());

    Gauge& g1 = scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate);
    g1.set(5);
    EXPECT_TRUE(g1.used());

    TextReadout& t1 = scope->textReadoutFromString("t1");
    t1.set("hello");
    EXPECT_TRUE(t1.used());

    Histogram& h1 = scope->histogramFromString("h1", Histogram::Unit::Unspecified);
    EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
    h1.recordValue(1);
    store_->mergeHistograms([]() -> void {});

    // Eviction only marks unused but does not remove the counters.
    g1.set(0); // Make value 0 so it can be marked unused
    store_->evictUnused();

    EXPECT_EQ(&c1, &scope->counterFromString("c1"));
    EXPECT_FALSE(c1.used());
    EXPECT_EQ(1, c1.value());
    EXPECT_EQ(1UL, store_->counters().size());

    EXPECT_EQ(&g1, &scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate));
    EXPECT_EQ(&g1, &scope1->gaugeFromString("g1", Gauge::ImportMode::Accumulate));
    EXPECT_FALSE(g1.used());
    EXPECT_EQ(0, g1.value());
    EXPECT_EQ(1UL, store_->gauges().size());

    EXPECT_EQ(&t1, &scope->textReadoutFromString("t1"));
    EXPECT_EQ(&t1, &scope1->textReadoutFromString("t1"));
    EXPECT_FALSE(t1.used());
    EXPECT_EQ("hello", t1.value());
    EXPECT_EQ(1UL, store_->textReadouts().size());

    EXPECT_EQ(&h1, &scope->histogramFromString("h1", Histogram::Unit::Unspecified));
    EXPECT_EQ(&h1, &scope1->histogramFromString("h1", Histogram::Unit::Unspecified));
    EXPECT_FALSE(h1.used());
    EXPECT_EQ(1UL, store_->histograms().size());
  }

  // Gauge value was already made zero above

  // Eviction removes here.
  EXPECT_CALL(tls_, runOnAllThreads(_, _)).Times(testing::AtLeast(1));
  store_->evictUnused();
  EXPECT_EQ(0UL, store_->counters().size());
  EXPECT_EQ(0UL, store_->gauges().size());
  EXPECT_EQ(0UL, store_->textReadouts().size());
  EXPECT_EQ(0UL, store_->histograms().size());

  // Make sure no dangling data is on caches and it is safe to use the same metrics.
  {
    scope->counterFromString("c1").add(1);
    scope1->counterFromString("c1").add(1);
    scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate).set(5);
    scope1->gaugeFromString("g1", Gauge::ImportMode::Accumulate).set(5);
    scope->textReadoutFromString("t1").set("hello");
    scope1->textReadoutFromString("t1").set("hello");
    Histogram& h1 = scope->histogramFromString("h1", Histogram::Unit::Unspecified);
    EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
    h1.recordValue(1);
    Histogram& h2 = scope1->histogramFromString("h1", Histogram::Unit::Unspecified);
    EXPECT_EQ(&h1, &h2);
  }

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, EvictionGaugesInterleavedOperations) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope = store_->rootScope()->createScope("scope.", /*evictable=*/true);

  // 1. Create gauge and PAIRED_ADD (add)
  Gauge& g1 = scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  g1.add(10);
  EXPECT_EQ(10, g1.value());
  EXPECT_TRUE(g1.used());

  // Hold a reference to prevent destruction upon eviction
  GaugeSharedPtr g1_ref = TestUtility::findGauge(*store_, "scope.g1");
  ASSERT_NE(g1_ref, nullptr);

  // 2. MarkUnused / Evict
  // First pass marks unused. Note that evictUnused() only removes if it was ALREADY unused.
  // Since we just used it (g1.add(10)), the first call will only mark it as unused.
  g1.sub(10); // Make value 0 so it can be marked unused
  store_->evictUnused();
  EXPECT_FALSE(g1.used());
  EXPECT_EQ(1UL, store_->gauges().size());

  // Second pass evicts from scope cache because it is now unused.
  EXPECT_CALL(tls_, runOnAllThreads(_, _)).Times(testing::AtLeast(1));
  store_->evictUnused();

  // Verify removed from scope
  StatNameManagedStorage g1_name("scope.g1", symbol_table_);
  EXPECT_FALSE(scope->findGauge(g1_name.statName()).has_value());

  // Verify still in store (allocator) due to held ref
  EXPECT_EQ(1UL, store_->gauges().size());

  // 3. Interleaved PAIRED_ADD (add) on the held reference
  g1_ref->add(5);
  EXPECT_EQ(5, g1_ref->value());
  EXPECT_TRUE(g1_ref->used());

  // 4. Re-resolve and PAIRED_SUBTRACT (sub)
  Gauge& g1_resurrected = scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate);

  // Should be the same object
  EXPECT_EQ(g1_ref.get(), &g1_resurrected);

  // Value should be preserved
  EXPECT_EQ(5, g1_resurrected.value());

  // Perform subtract
  g1_resurrected.sub(5);
  EXPECT_EQ(0, g1_resurrected.value());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, EvictionGauges) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope = store_->rootScope()->createScope("scope.", /*evictable=*/true);

  // 1. Create gauge and add to make it non-zero
  Gauge& g1 = scope->gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  g1.add(10);
  EXPECT_EQ(10, g1.value());
  EXPECT_TRUE(g1.used());

  // First pass marks unused. Note that evictUnused() only removes if it was ALREADY unused.
  store_->evictUnused();
  EXPECT_TRUE(g1.used()); // Value was non-zero, it should stay used.
  EXPECT_EQ(1UL, store_->gauges().size());

  // Second pass would normally evict from scope cache if it was zero, but since it's non-zero,
  // it should stay.
  store_->evictUnused();

  // Verify STILL in scope
  StatNameManagedStorage g1_name("scope.g1", symbol_table_);
  auto found_gauge = scope->findGauge(g1_name.statName());
  ASSERT_TRUE(found_gauge.has_value());
  EXPECT_EQ(&g1, &(found_gauge.value().get()));

  // Verify still in store (allocator)
  EXPECT_EQ(1UL, store_->gauges().size());

  // 2. Now subtract to make it zero and evict
  g1.sub(10);
  EXPECT_EQ(0, g1.value());

  // First pass marks unused
  store_->evictUnused();
  main_thread_dispatcher_.run(Event::Dispatcher::RunType::NonBlock);

  // Second pass actually evicts it here
  EXPECT_CALL(tls_, runOnAllThreads(_, _)).Times(testing::AtLeast(1));
  store_->evictUnused();
  main_thread_dispatcher_.run(Event::Dispatcher::RunType::NonBlock);

  // Verify removed from scope
  EXPECT_FALSE(scope->findGauge(g1_name.statName()).has_value());

  // Verify removed from store
  EXPECT_EQ(0UL, store_->gauges().size());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, NestedScopes) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  ScopeSharedPtr scope1 = store_->createScope("scope1.");
  Counter& c1 = scope1->counterFromString("foo.bar");
  EXPECT_EQ("scope1.foo.bar", c1.name());
  StatNameManagedStorage c1_name("scope1.foo.bar", symbol_table_);
  auto found_counter = scope1->findCounter(c1_name.statName());
  ASSERT_TRUE(found_counter.has_value());
  EXPECT_EQ(&c1, &found_counter.ref());

  ScopeSharedPtr scope2 = scope1->createScope("foo.");
  Counter& c2 = scope2->counterFromString("bar");
  EXPECT_EQ(&c1, &c2);
  EXPECT_EQ("scope1.foo.bar", c2.name());
  StatNameManagedStorage c2_name("scope1.foo.bar", symbol_table_);
  auto found_counter2 = scope2->findCounter(c2_name.statName());
  ASSERT_TRUE(found_counter2.has_value());

  // Different allocations point to the same referenced counted backing memory.
  c1.inc();
  EXPECT_EQ(1UL, c1.value());
  EXPECT_EQ(c1.value(), c2.value());

  Gauge& g1 = scope2->gaugeFromString("some_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ("scope1.foo.some_gauge", g1.name());

  TextReadout& t1 = scope2->textReadoutFromString("some_string");
  EXPECT_EQ("scope1.foo.some_string", t1.name());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, OverlappingScopes) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  // Both scopes point to the same namespace. This can happen during reload of a cluster for
  // example.
  ScopeSharedPtr scope1 = store_->createScope("scope1.");
  ScopeSharedPtr scope2 = store_->createScope("scope1.");

  // We will call alloc twice, but they should point to the same backing storage.
  Counter& c1 = scope1->counterFromString("c");
  Counter& c2 = scope2->counterFromString("c");
  EXPECT_EQ(&c1, &c2);
  c1.inc();
  EXPECT_EQ(1UL, c1.value());
  EXPECT_EQ(1UL, c2.value());
  c2.inc();
  EXPECT_EQ(2UL, c1.value());
  EXPECT_EQ(2UL, c2.value());

  // We should dedup when we fetch all counters to handle the overlapping case.
  EXPECT_EQ(1UL, store_->counters().size());

  // Gauges should work the same way.
  Gauge& g1 = scope1->gaugeFromString("g", Gauge::ImportMode::Accumulate);
  Gauge& g2 = scope2->gaugeFromString("g", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&g1, &g2);
  g1.set(5);
  EXPECT_EQ(5UL, g1.value());
  EXPECT_EQ(5UL, g2.value());
  g2.set(1);
  EXPECT_EQ(1UL, g1.value());
  EXPECT_EQ(1UL, g2.value());
  EXPECT_EQ(1UL, store_->gauges().size());

  // TextReadouts should work just like gauges.
  TextReadout& t1 = scope1->textReadoutFromString("b");
  TextReadout& t2 = scope2->textReadoutFromString("b");
  EXPECT_EQ(&t1, &t2);

  t1.set("hello");
  EXPECT_EQ("hello", t1.value());
  EXPECT_EQ("hello", t2.value());
  t2.set("goodbye");
  EXPECT_EQ("goodbye", t1.value());
  EXPECT_EQ("goodbye", t2.value());
  EXPECT_EQ(1UL, store_->textReadouts().size());

  // Deleting scope 1 will call free but will be reference counted. It still leaves scope 2 valid.
  scope1.reset();
  c2.inc();
  EXPECT_EQ(3UL, c2.value());
  EXPECT_EQ(1UL, store_->counters().size());
  g2.set(10);
  EXPECT_EQ(10UL, g2.value());
  EXPECT_EQ(1UL, store_->gauges().size());
  t2.set("abc");
  EXPECT_EQ("abc", t2.value());
  EXPECT_EQ(1UL, store_->textReadouts().size());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, TextReadoutAllLengths) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  TextReadout& t = scope_.textReadoutFromString("t");
  EXPECT_EQ("", t.value());
  std::string str;
  // ASCII
  for (int i = 0; i < 15; i++) {
    str += ('a' + i);
    t.set(std::string(str));
    EXPECT_EQ(str, t.value());
  }

  // Non-ASCII
  str = "";
  for (int i = 0; i < 15; i++) {
    str += ('\xEE' + i);
    t.set(std::string(str));
    EXPECT_EQ(str, t.value());
  }

  // Null bytes ok; the TextReadout implementation doesn't use null termination in its storage
  t.set(std::string("\x00", 1));
  EXPECT_EQ(std::string("\x00", 1), t.value());
  t.set(std::string("\x00\x00\x00", 3));
  EXPECT_EQ(std::string("\x00\x00\x00", 3), t.value());
  EXPECT_NE(std::string("\x00", 1), t.value());
  EXPECT_NE(std::string("", 0), t.value());

  // No Truncation to 15
  t.set("aaaabbbbccccdddX");
  EXPECT_EQ("aaaabbbbccccdddX", t.value());
  t.set("aaaabbbbccccdddXX");
  EXPECT_EQ("aaaabbbbccccdddXX", t.value());
  t.set("aaaabbbbccccdddXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX");
  // EXPECT_EQ("aaaabbbbccccddd", t.value());

  // Can set back to empty
  t.set("");
  EXPECT_EQ("", t.value());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, SharedScopes) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  std::vector<ConstScopeSharedPtr> scopes;

  // Verifies shared_ptr functionality by creating some scopes, iterating
  // through them from the store and saving them in a vector, dropping the
  // references, and then referencing the scopes, verifying their names.
  {
    ScopeSharedPtr scope1 = store_->createScope("scope1.");
    ScopeSharedPtr scope2 = store_->createScope("scope2.");
    store_->forEachScope(
        [](size_t) {}, [&scopes](const Scope& scope) { scopes.push_back(scope.getConstShared()); });
  }
  ASSERT_EQ(3,
            scopes.size()); // For some reason there are two scopes created with name "" by default.
  store_->symbolTable().sortByStatNames<ConstScopeSharedPtr>(
      scopes.begin(), scopes.end(),
      [](const ConstScopeSharedPtr& scope) -> StatName { return scope->prefix(); });
  EXPECT_EQ("", store_->symbolTable().toString(scopes[0]->prefix())); // default scope
  EXPECT_EQ("scope1", store_->symbolTable().toString(scopes[1]->prefix()));
  EXPECT_EQ("scope2", store_->symbolTable().toString(scopes[2]->prefix()));

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

class CountingTagProducer : public TagProducer {
public:
  CountingTagProducer() : producer_(TagProducerImpl::createTagProducer({}, {}).value()) {}

  std::string produceTags(absl::string_view name, TagVector& tags) const override {
    ++calls_;
    return producer_->produceTags(name, tags);
  }

  const TagVector& fixedTags() const override { return producer_->fixedTags(); }

  mutable std::atomic<uint64_t> calls_{0};
  const TagProducerPtr producer_;
};

class StatsThreadLocalStoreTagExtractionTest : public StatsThreadLocalStoreTest,
                                               public testing::WithParamInterface<bool> {
public:
  StatsThreadLocalStoreTagExtractionTest() {
    auto producer = std::make_unique<CountingTagProducer>();
    producer_ = producer.get();
    store_->setTagProducer(std::move(producer));
    if (GetParam()) {
      store_->initializeThreading(main_thread_dispatcher_, tls_);
    }
  }

  CountingTagProducer* producer_;
};

INSTANTIATE_TEST_SUITE_P(WithAndWithoutTls, StatsThreadLocalStoreTagExtractionTest,
                         testing::Bool());

TEST_P(StatsThreadLocalStoreTagExtractionTest, ExistingNamesSkipTagExtraction) {
  auto first = store_->createScope("vhost.foo.");
  Counter& counter = first->counterFromString("vcluster.bar.c");
  Gauge& gauge = first->gaugeFromString("vcluster.bar.g", Gauge::ImportMode::Uninitialized);
  TextReadout& text = first->textReadoutFromString("vcluster.bar.t");
  EXPECT_EQ(3, producer_->calls_);
  counter.inc();
  gauge.set(7);
  text.set("value");

  auto second = store_->createScope("vhost.foo.");
  for (uint32_t i = 0; i < 2; ++i) {
    EXPECT_EQ(&counter, &second->counterFromString("vcluster.bar.c"));
    EXPECT_EQ(&gauge, &second->gaugeFromString("vcluster.bar.g", Gauge::ImportMode::Accumulate));
    EXPECT_EQ(&text, &second->textReadoutFromString("vcluster.bar.t"));
    EXPECT_EQ(3, producer_->calls_);
  }
  EXPECT_EQ(Gauge::ImportMode::Accumulate, gauge.importMode());
  EXPECT_EQ(1, counter.value());
  EXPECT_EQ(7, gauge.value());
  EXPECT_EQ("value", text.value());
  EXPECT_EQ("vhost.vcluster.c", counter.tagExtractedName());
  EXPECT_EQ("vhost.vcluster.g", gauge.tagExtractedName());
  EXPECT_EQ("vhost.vcluster.t", text.tagExtractedName());
  for (const Metric* stat : {static_cast<Metric*>(&counter), static_cast<Metric*>(&gauge),
                             static_cast<Metric*>(&text)}) {
    EXPECT_THAT(stat->tags(), UnorderedElementsAre(Tag{"envoy.virtual_host", "foo"},
                                                   Tag{"envoy.virtual_cluster", "bar"}));
    EXPECT_FALSE(stat->noTagExtraction());
  }

  Counter& new_counter = second->counterFromString("vcluster.baz.c");
  Gauge& new_gauge = second->gaugeFromString("vcluster.baz.g", Gauge::ImportMode::NeverImport);
  TextReadout& new_text = second->textReadoutFromString("vcluster.baz.t");
  EXPECT_EQ(6, producer_->calls_);
  EXPECT_EQ("vhost.vcluster.c", new_counter.tagExtractedName());
  EXPECT_EQ("vhost.vcluster.g", new_gauge.tagExtractedName());
  EXPECT_EQ("vhost.vcluster.t", new_text.tagExtractedName());
  for (const Metric* stat : {static_cast<Metric*>(&new_counter), static_cast<Metric*>(&new_gauge),
                             static_cast<Metric*>(&new_text)}) {
    EXPECT_THAT(stat->tags(), UnorderedElementsAre(Tag{"envoy.virtual_host", "foo"},
                                                   Tag{"envoy.virtual_cluster", "baz"}));
  }
}

class CountingHistogramSettings : public HistogramSettings {
public:
  ConstSupportedBuckets& buckets(absl::string_view) const override {
    ++bucket_calls_;
    return alternate_ ? alternate_buckets_ : original_buckets_;
  }
  std::optional<uint32_t> bins(absl::string_view) const override {
    ++bin_calls_;
    return alternate_ ? 200 : 100;
  }

  ConstSupportedBuckets original_buckets_{1, 10, 100};
  ConstSupportedBuckets alternate_buckets_{2, 20, 200};
  bool alternate_{false};
  mutable uint64_t bucket_calls_{0};
  mutable uint64_t bin_calls_{0};
};

TEST_P(StatsThreadLocalStoreTagExtractionTest, ExistingHistogramsSkipTagExtraction) {
  auto settings = std::make_unique<CountingHistogramSettings>();
  auto& counting = *settings;
  store_->setHistogramSettings(std::move(settings));
  auto first = store_->createScope("vhost.foo.");
  Histogram& histogram = first->histogramFromString("vcluster.bar.h", Histogram::Unit::Bytes);
  ASSERT_EQ(1, producer_->calls_);
  EXPECT_EQ(1, counting.bucket_calls_);
  EXPECT_EQ(1, counting.bin_calls_);
  counting.alternate_ = true;
  auto second = store_->createScope("vhost.foo.");
  for (uint32_t i = 0; i < 2; ++i) {
    EXPECT_EQ(&histogram,
              &second->histogramFromString("vcluster.bar.h", Histogram::Unit::Milliseconds));
  }
  EXPECT_EQ(1, producer_->calls_);
  EXPECT_EQ(1, counting.bucket_calls_);
  EXPECT_EQ(1, counting.bin_calls_);
  EXPECT_EQ(Histogram::Unit::Bytes, histogram.unit());
  EXPECT_EQ("vhost.vcluster.h", histogram.tagExtractedName());
  EXPECT_THAT(histogram.tags(), UnorderedElementsAre(Tag{"envoy.virtual_host", "foo"},
                                                     Tag{"envoy.virtual_cluster", "bar"}));
  auto& parent = dynamic_cast<ParentHistogramImpl&>(histogram);
  EXPECT_EQ(100, parent.bins());
  EXPECT_EQ(counting.original_buckets_, parent.cumulativeStatistics().supportedBuckets());

  Histogram& fresh = second->histogramFromString("vcluster.baz.h", Histogram::Unit::Milliseconds);
  EXPECT_EQ(2, producer_->calls_);
  EXPECT_EQ(2, counting.bucket_calls_);
  EXPECT_EQ(2, counting.bin_calls_);
  EXPECT_EQ(Histogram::Unit::Milliseconds, fresh.unit());
  EXPECT_EQ("vhost.vcluster.h", fresh.tagExtractedName());
  EXPECT_THAT(fresh.tags(), UnorderedElementsAre(Tag{"envoy.virtual_host", "foo"},
                                                 Tag{"envoy.virtual_cluster", "baz"}));
  auto& fresh_parent = dynamic_cast<ParentHistogramImpl&>(fresh);
  EXPECT_EQ(200, fresh_parent.bins());
  EXPECT_EQ(counting.alternate_buckets_, fresh_parent.cumulativeStatistics().supportedBuckets());
  first.reset();
  EXPECT_EQ(&histogram, &second->histogramFromString("vcluster.bar.h", Histogram::Unit::Bytes));
  EXPECT_EQ(2, producer_->calls_);
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, ExplicitModeWithoutTagsReusesHistogram) {
  store_->setUseExplicitTags(true);
  auto first = store_->createScope("vhost.foo.");
  Histogram& histogram = first->histogramFromString("vcluster.bar.h", Histogram::Unit::Bytes);
  ASSERT_EQ(1, producer_->calls_);
  auto second = store_->createScope("vhost.foo.");
  EXPECT_EQ(&histogram, &second->histogramFromString("vcluster.bar.h", Histogram::Unit::Bytes));
  EXPECT_EQ(1, producer_->calls_);
  EXPECT_EQ("vhost.vcluster.h", histogram.tagExtractedName());
  EXPECT_THAT(histogram.tags(), UnorderedElementsAre(Tag{"envoy.virtual_host", "foo"},
                                                     Tag{"envoy.virtual_cluster", "bar"}));
  EXPECT_NE(&histogram, &second->histogramFromString("vcluster.baz.h", Histogram::Unit::Bytes));
  EXPECT_EQ(2, producer_->calls_);
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, HistogramsAfterShutdownStayOutOfRegistry) {
  auto first = store_->createScope("vhost.foo.");
  Histogram& original = first->histogramFromString("h", Histogram::Unit::Bytes);
  ASSERT_EQ(1, producer_->calls_);
  ASSERT_EQ(1, store_->histograms().size());
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  ASSERT_TRUE(store_->histograms().empty());

  auto second = store_->createScope("vhost.foo.");
  Histogram& histogram = second->histogramFromString("h", Histogram::Unit::Milliseconds);
  EXPECT_NE(&original, &histogram);
  EXPECT_EQ(Histogram::Unit::Milliseconds, histogram.unit());
  EXPECT_EQ(original.tags(), histogram.tags());
  EXPECT_EQ(original.tagExtractedStatName(), histogram.tagExtractedStatName());
  EXPECT_EQ(2, producer_->calls_);
  EXPECT_TRUE(store_->histograms().empty());
  EXPECT_EQ(&histogram, &second->histogramFromString("h", Histogram::Unit::Milliseconds));
  EXPECT_EQ(2, producer_->calls_);
  EXPECT_TRUE(store_->histograms().empty());
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, HistogramFirstRecordReusesParentTags) {
  Histogram& histogram =
      scope_.histogramFromString("vhost.foo.vcluster.bar.h", Histogram::Unit::Milliseconds);
  ASSERT_EQ(1, producer_->calls_);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 42, _));
  histogram.recordValue(42);
  EXPECT_EQ(1, producer_->calls_);
  if (GetParam()) {
    const auto local = ThreadLocalStoreTestingPeer::findTlsHistogram(*store_, histogram.statName());
    ASSERT_NE(nullptr, local);
    EXPECT_EQ(histogram.tagExtractedStatName(), local->tagExtractedStatName());
    EXPECT_EQ(histogram.tags(), local->tags());
    EXPECT_EQ(histogram.unit(), local->unit());
  }
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 43, _));
  histogram.recordValue(43);
  EXPECT_EQ(1, producer_->calls_);
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, ExplicitHistogramTagsReusedOnFirstRecord) {
  StatNamePool pool(symbol_table_);
  const StatNameTagVector tags{{pool.add("source"), pool.add("service")}};
  for (bool explicit_tags : {false, true}) {
    store_->setUseExplicitTags(explicit_tags);
    auto first = store_->createScope(explicit_tags ? "explicit" : "legacy");
    auto second = store_->createScope(explicit_tags ? "explicit" : "legacy");
    Histogram& histogram =
        first->histogramFromStatNameWithTags(pool.add("h"), tags, Histogram::Unit::Bytes);
    EXPECT_EQ(&histogram,
              &second->histogramFromStatNameWithTags(pool.add("h"), tags, Histogram::Unit::Bytes));
    EXPECT_THAT(histogram.tags(), UnorderedElementsAre(Tag{"source", "service"}));
    const auto name = histogram.tagExtractedStatName();
    EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 42, _))
        .WillOnce([&](const Histogram& delivered, uint64_t, TagSpan) {
          EXPECT_EQ(name, delivered.tagExtractedStatName());
          EXPECT_THAT(delivered.tags(), UnorderedElementsAre(Tag{"source", "service"}));
        });
    histogram.recordValue(42);
    EXPECT_EQ(0, producer_->calls_);
    if (GetParam()) {
      const auto local =
          ThreadLocalStoreTestingPeer::findTlsHistogram(*store_, histogram.statName());
      ASSERT_NE(nullptr, local);
      EXPECT_EQ(name, local->tagExtractedStatName());
      EXPECT_EQ(histogram.tags(), local->tags());
    }
  }
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, HistogramLimitOnlyRejectsNewRegistryNames) {
  auto first = store_->createScope("scope.");
  Histogram& existing = first->histogramFromString("existing", Histogram::Unit::Bytes);
  auto limited = store_->createScope("scope.", true, {{}, {}, 1});
  Histogram& admitted = limited->histogramFromString("admitted", Histogram::Unit::Bytes);
  ASSERT_FALSE(admitted.name().empty());
  ASSERT_EQ(2, producer_->calls_);
  const auto overflow = TestUtility::findCounter(*store_, "server.stats_overflow.histogram");
  ASSERT_NE(nullptr, overflow);
  const uint64_t before = overflow->value();
  EXPECT_EQ(&existing, &limited->histogramFromString("existing", Histogram::Unit::Bytes));
  EXPECT_EQ(before, overflow->value());
  EXPECT_EQ(2, producer_->calls_);
  for (uint64_t i = 1; i <= 2; ++i) {
    EXPECT_TRUE(limited->histogramFromString("new", Histogram::Unit::Bytes).name().empty());
    EXPECT_EQ(before + i, overflow->value());
  }
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, ExplicitTagsPreservedAcrossScopes) {
  StatNamePool pool(symbol_table_);
  const StatNameTagVector tags{{pool.add("source"), pool.add("service")}};
  for (bool explicit_tags : {false, true}) {
    store_->setUseExplicitTags(explicit_tags);
    auto first = store_->createScope(explicit_tags ? "explicit" : "legacy");
    auto second = store_->createScope(explicit_tags ? "explicit" : "legacy");
    auto make_stats = [&](Scope& scope) -> std::vector<Metric*> {
      return {&scope.counterFromStatNameWithTags(pool.add("c"), tags),
              &scope.gaugeFromStatNameWithTags(pool.add("g"), tags, Gauge::ImportMode::NeverImport),
              &scope.textReadoutFromStatNameWithTags(pool.add("t"), tags)};
    };
    auto original = make_stats(*first);
    EXPECT_EQ(original, make_stats(*second));
    for (const auto* stat : original) {
      EXPECT_THAT(stat->tags(), UnorderedElementsAre(Tag{"source", "service"}));
      EXPECT_TRUE(stat->noTagExtraction());
    }
    EXPECT_EQ(0, producer_->calls_);
  }
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, MatcherRejectsBeforeAllocatorLookup) {
  scope_.counterFromString("c.rejected");
  scope_.gaugeFromString("g.rejected", Gauge::ImportMode::NeverImport);
  scope_.textReadoutFromString("t.rejected");
  scope_.histogramFromString("h.rejected", Histogram::Unit::Bytes);
  ASSERT_EQ(4, producer_->calls_);

  envoy::config::metrics::v3::StatsConfig config;
  config.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_suffix("rejected");
  auto matcher = std::make_shared<StatsMatcherImpl>(config, symbol_table_, context_);
  auto rejecting = scope_.createScope("", false, {}, matcher);
  for (uint32_t i = 0; i < 2; ++i) {
    EXPECT_TRUE(rejecting->counterFromString("c.rejected").name().empty());
    EXPECT_TRUE(
        rejecting->gaugeFromString("g.rejected", Gauge::ImportMode::NeverImport).name().empty());
    EXPECT_TRUE(rejecting->textReadoutFromString("t.rejected").name().empty());
    EXPECT_TRUE(rejecting->counterFromString("new.rejected").name().empty());
    EXPECT_TRUE(
        rejecting->histogramFromString("h.rejected", Histogram::Unit::Bytes).name().empty());
    EXPECT_TRUE(
        rejecting->histogramFromString("new.rejected", Histogram::Unit::Bytes).name().empty());
  }
  EXPECT_EQ(4, producer_->calls_);
}

TEST_P(StatsThreadLocalStoreTagExtractionTest, CounterLimitRejectsExistingAllocatorName) {
  auto first = store_->createScope("scope.");
  Counter& existing = first->counterFromString("existing");
  existing.add(7);
  auto limited = store_->createScope("scope.", true, {1, {}, {}});
  Counter& admitted = limited->counterFromString("admitted");
  admitted.inc();
  ASSERT_EQ("scope.existing", existing.name());
  ASSERT_EQ("scope.admitted", admitted.name());
  ASSERT_EQ(2, producer_->calls_);
  const auto overflow = TestUtility::findCounter(*store_, "server.stats_overflow.counter");
  ASSERT_NE(nullptr, overflow.get());
  const uint64_t initial_overflow = overflow->value();
  const size_t initial_counters = store_->counters().size();

  for (uint64_t i = 1; i <= 2; ++i) {
    Counter& rejected = limited->counterFromString("existing");
    EXPECT_EQ(&store_->nullCounter(), &rejected);
    EXPECT_TRUE(rejected.name().empty());
    EXPECT_EQ(initial_overflow + i, overflow->value());
    EXPECT_FALSE(limited->findCounter(existing.statName()));
    EXPECT_EQ(initial_counters, store_->counters().size());
    size_t scope_counters = 0;
    limited->iterate(IterateFn<Counter>([&](const CounterSharedPtr& counter) {
      EXPECT_EQ(&admitted, counter.get());
      ++scope_counters;
      return true;
    }));
    EXPECT_EQ(1, scope_counters);
    EXPECT_EQ(&admitted, &limited->counterFromString("admitted"));
    EXPECT_EQ(1, admitted.value());
    EXPECT_EQ(&existing, &first->counterFromString("existing"));
    EXPECT_EQ(7, existing.value());
    EXPECT_EQ(2, producer_->calls_);
  }
}

TEST_F(StatsThreadLocalStoreTest, DeletedStatsExtractTagsAgain) {
  auto producer = std::make_unique<CountingTagProducer>();
  const auto& counting = *producer;
  store_->setTagProducer(std::move(producer));
  Counter& counter = scope_.counterFromString("vhost.foo.c");
  Gauge& gauge = scope_.gaugeFromString("vhost.foo.g", Gauge::ImportMode::NeverImport);
  TextReadout& text = scope_.textReadoutFromString("vhost.foo.t");
  Histogram& histogram = scope_.histogramFromString("vhost.foo.h", Histogram::Unit::Bytes);
  ASSERT_EQ(4, counting.calls_);
  counter.inc();
  gauge.set(7);
  text.set("deleted");

  envoy::config::metrics::v3::StatsConfig config;
  config.mutable_stats_matcher()->set_reject_all(true);
  store_->setStatsMatcher(std::make_unique<StatsMatcherImpl>(config, symbol_table_, context_));
  auto fresh = store_->createScope("");
  EXPECT_TRUE(fresh->counterFromString("vhost.foo.c").name().empty());
  EXPECT_EQ(4, counting.calls_);
  store_->setStatsMatcher(std::make_unique<StatsMatcherImpl>());

  Counter& new_counter = fresh->counterFromString("vhost.foo.c");
  Gauge& new_gauge = fresh->gaugeFromString("vhost.foo.g", Gauge::ImportMode::NeverImport);
  TextReadout& new_text = fresh->textReadoutFromString("vhost.foo.t");
  Histogram& new_histogram = fresh->histogramFromString("vhost.foo.h", Histogram::Unit::Bytes);
  EXPECT_EQ(8, counting.calls_);
  EXPECT_NE(&histogram, &new_histogram);
  EXPECT_EQ(histogram.tags(), new_histogram.tags());
  EXPECT_EQ(histogram.tagExtractedStatName(), new_histogram.tagExtractedStatName());
  EXPECT_NE(&counter, &new_counter);
  EXPECT_NE(&gauge, &new_gauge);
  EXPECT_NE(&text, &new_text);
  EXPECT_EQ(counter.tags(), new_counter.tags());
  EXPECT_EQ(gauge.tags(), new_gauge.tags());
  EXPECT_EQ(text.tags(), new_text.tags());
  EXPECT_EQ(0, new_counter.value());
  EXPECT_EQ(0, new_gauge.value());
  EXPECT_TRUE(new_text.value().empty());
}

TEST_F(StatsThreadLocalStoreTest, DeletedHistogramsExtractTagsAgainWithTls) {
  auto producer = std::make_unique<CountingTagProducer>();
  const auto& counting = *producer;
  store_->setTagProducer(std::move(producer));
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  Histogram& original = scope_.histogramFromString("vhost.foo.h", Histogram::Unit::Bytes);
  ASSERT_EQ(1, counting.calls_);

  envoy::config::metrics::v3::StatsConfig config;
  config.mutable_stats_matcher()->set_reject_all(true);
  store_->setStatsMatcher(std::make_unique<StatsMatcherImpl>(config, symbol_table_, context_));
  EXPECT_TRUE(store_->histograms().empty());
  auto fresh = store_->createScope("");
  EXPECT_TRUE(fresh->histogramFromString("vhost.foo.h", Histogram::Unit::Bytes).name().empty());
  EXPECT_EQ(1, counting.calls_);
  store_->setStatsMatcher(std::make_unique<StatsMatcherImpl>());

  Histogram& histogram = fresh->histogramFromString("vhost.foo.h", Histogram::Unit::Bytes);
  EXPECT_NE(&original, &histogram);
  EXPECT_EQ(original.tags(), histogram.tags());
  EXPECT_EQ(original.tagExtractedStatName(), histogram.tagExtractedStatName());
  EXPECT_EQ(2, counting.calls_);
  EXPECT_EQ(&histogram, &fresh->histogramFromString("vhost.foo.h", Histogram::Unit::Bytes));
  EXPECT_EQ(2, counting.calls_);
  ASSERT_EQ(1, store_->histograms().size());
  EXPECT_EQ(&histogram, store_->histograms()[0].get());
}

TEST_F(StatsThreadLocalStoreTest, ExtractAndAppendTagsFixedValue) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  envoy::config::metrics::v3::StatsConfig stats_config;
  auto* tag_specifier = stats_config.add_stats_tags();
  tag_specifier->set_tag_name("foo");
  tag_specifier->set_fixed_value("bar");

  const Stats::TagVector tags_vector;
  store_->setTagProducer(TagProducerImpl::createTagProducer(stats_config, tags_vector).value());

  StatNamePool pool(symbol_table_);
  StatNameTagVector tags{{pool.add("a"), pool.add("b")}};
  store_->extractAndAppendTags(pool.add("c1"), pool, tags);

  // Fixed values are fixed tags of the store, not extracted into each stat.
  ASSERT_EQ(1, tags.size());
  EXPECT_EQ("a", symbol_table_.toString(tags[0].first));
  EXPECT_EQ("b", symbol_table_.toString(tags[0].second));
  EXPECT_THAT(store_->fixedTags(), ElementsAre(Tag{"foo", "bar"}));
}

TEST_F(StatsThreadLocalStoreTest, FixedTagsAreNotStoredInStats) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  store_->setTagProducer(TagProducerImpl::createTagProducer(
                             envoy::config::metrics::v3::StatsConfig(), {{"cli_tag", "cli_value"}})
                             .value());

  Counter& legacy = scope_.counterFromString("cluster.foo.c1");
  EXPECT_THAT(legacy.tags(), ElementsAre(Tag{"envoy.cluster_name", "foo"}));

  StatNamePool pool(symbol_table_);
  const StatNameTagVector explicit_tags{{pool.add("k"), pool.add("v")}};
  Counter& with_tags = scope_.counterFromStatNameWithTags(pool.add("c2"), explicit_tags);
  EXPECT_THAT(with_tags.tags(), ElementsAre(Tag{"k", "v"}));

  EXPECT_THAT(store_->fixedTags(), ElementsAre(Tag{"cli_tag", "cli_value"}));
}

TEST_F(StatsThreadLocalStoreTest, FixedTagsDeliveredWithHistogramSample) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  store_->setTagProducer(TagProducerImpl::createTagProducer(
                             envoy::config::metrics::v3::StatsConfig(), {{"cli_tag", "cli_value"}})
                             .value());

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 7, _))
      .WillOnce([](const Histogram&, uint64_t, TagSpan fixed_tags) {
        EXPECT_THAT(fixed_tags, ElementsAre(Tag{"cli_tag", "cli_value"}));
      });
  h1.recordValue(7);
}

TEST_F(StatsThreadLocalStoreTest, FixedTagsReplacedWithTagProducer) {
  store_->setTagProducer(TagProducerImpl::createTagProducer(
                             envoy::config::metrics::v3::StatsConfig(), {{"a", "1"}, {"b", "2"}})
                             .value());
  EXPECT_EQ(2, store_->fixedTags().size());

  store_->setTagProducer(
      TagProducerImpl::createTagProducer(envoy::config::metrics::v3::StatsConfig(), {}).value());
  EXPECT_TRUE(store_->fixedTags().empty());
}

TEST_F(StatsThreadLocalStoreTest, ExtractAndAppendTagsRegexValueNoMatch) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  envoy::config::metrics::v3::StatsConfig stats_config;
  auto* tag_specifier = stats_config.add_stats_tags();
  tag_specifier->set_tag_name("foo");
  tag_specifier->set_regex("bar");

  const Stats::TagVector tags_vector;
  store_->setTagProducer(TagProducerImpl::createTagProducer(stats_config, tags_vector).value());

  StatNamePool pool(symbol_table_);
  StatNameTagVector tags{{pool.add("a"), pool.add("b")}};
  store_->extractAndAppendTags(pool.add("c1"), pool, tags);

  ASSERT_EQ(1, tags.size());
  EXPECT_EQ("a", symbol_table_.toString(tags[0].first));
  EXPECT_EQ("b", symbol_table_.toString(tags[0].second));
}

TEST_F(StatsThreadLocalStoreTest, ExtractAndAppendTagsRegexValueWithMatch) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  envoy::config::metrics::v3::StatsConfig stats_config;
  auto* tag_specifier = stats_config.add_stats_tags();
  tag_specifier->set_tag_name("foo_tag");
  tag_specifier->set_regex("^foo.(.+)");

  const Stats::TagVector tags_vector;
  store_->setTagProducer(TagProducerImpl::createTagProducer(stats_config, tags_vector).value());

  StatNamePool pool(symbol_table_);
  StatNameTagVector tags{{pool.add("a"), pool.add("b")}};
  store_->extractAndAppendTags(pool.add("foo.bar"), pool, tags);

  ASSERT_EQ(2, tags.size());
  EXPECT_EQ("a", symbol_table_.toString(tags[0].first));
  EXPECT_EQ("b", symbol_table_.toString(tags[0].second));
  EXPECT_EQ("foo_tag", symbol_table_.toString(tags[1].first));
  EXPECT_EQ("bar", symbol_table_.toString(tags[1].second));
}

TEST_F(StatsThreadLocalStoreTest, ExtractAndAppendTagsRegexBuiltinExpression) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  envoy::config::metrics::v3::StatsConfig stats_config;
  const Stats::TagVector tags_vector;
  store_->setTagProducer(TagProducerImpl::createTagProducer(stats_config, tags_vector).value());

  StatNamePool pool(symbol_table_);
  StatNameTagVector tags{{pool.add("a"), pool.add("b")}};
  store_->extractAndAppendTags(pool.add("cluster.foo.bar"), pool, tags);

  ASSERT_EQ(2, tags.size());
  EXPECT_EQ("a", symbol_table_.toString(tags[0].first));
  EXPECT_EQ("b", symbol_table_.toString(tags[0].second));
  EXPECT_EQ("envoy.cluster_name", symbol_table_.toString(tags[1].first));
  EXPECT_EQ("foo", symbol_table_.toString(tags[1].second));
}

class LookupWithStatNameTest : public ThreadLocalStoreNoMocksMixin, public testing::Test {};

TEST_F(LookupWithStatNameTest, All) {
  ScopeSharedPtr scope1 = scope_.scopeFromStatName(makeStatName("scope1"));
  Counter& c1 = scope_.counterFromStatName(makeStatName("c1"));
  Counter& c2 = scope1->counterFromStatName(makeStatName("c2"));
  EXPECT_EQ("c1", c1.name());
  EXPECT_EQ("scope1.c2", c2.name());
  EXPECT_EQ("c1", c1.tagExtractedName());
  EXPECT_EQ("scope1.c2", c2.tagExtractedName());
  EXPECT_EQ(0, c1.tags().size());
  EXPECT_EQ(0, c1.tags().size());

  Gauge& g1 = scope_.gaugeFromStatName(makeStatName("g1"), Gauge::ImportMode::Accumulate);
  Gauge& g2 = scope1->gaugeFromStatName(makeStatName("g2"), Gauge::ImportMode::Accumulate);
  EXPECT_EQ("g1", g1.name());
  EXPECT_EQ("scope1.g2", g2.name());
  EXPECT_EQ("g1", g1.tagExtractedName());
  EXPECT_EQ("scope1.g2", g2.tagExtractedName());
  EXPECT_EQ(0, g1.tags().size());
  EXPECT_EQ(0, g1.tags().size());

  Histogram& h1 = scope_.histogramFromStatName(makeStatName("h1"), Histogram::Unit::Unspecified);
  Histogram& h2 = scope1->histogramFromStatName(makeStatName("h2"), Histogram::Unit::Unspecified);
  store_->deliverHistogramToSinks(h2, 0);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("scope1.h2", h2.name());
  EXPECT_EQ("h1", h1.tagExtractedName());
  EXPECT_EQ("scope1.h2", h2.tagExtractedName());
  EXPECT_EQ(0, h1.tags().size());
  EXPECT_EQ(0, h2.tags().size());
  h1.recordValue(200);
  h2.recordValue(200);

  ScopeSharedPtr scope2 = scope1->scopeFromStatName(makeStatName("foo"));
  EXPECT_EQ("scope1.foo.bar", scope2->counterFromStatName(makeStatName("bar")).name());

  // Validate that we sanitize away bad characters in the stats prefix. This happens only
  // when constructing a stat from a string, not from a stat name.
  ScopeSharedPtr scope3 = scope1->createScope(std::string("foo:\0:.", 7));
  EXPECT_EQ("scope1.foo___.bar", scope3->counterFromString("bar").name());

  EXPECT_EQ(4UL, store_->counters().size());
  EXPECT_EQ(2UL, store_->gauges().size());
}

TEST_F(LookupWithStatNameTest, NotFound) {
  StatName not_found(makeStatName("not_found"));
  EXPECT_FALSE(scope_.findCounter(not_found));
  EXPECT_FALSE(scope_.findGauge(not_found));
  EXPECT_FALSE(scope_.findHistogram(not_found));
  EXPECT_FALSE(scope_.findTextReadout(not_found));
}

class StatsMatcherTLSTest : public StatsThreadLocalStoreTest {
public:
  envoy::config::metrics::v3::StatsConfig stats_config_;

  ~StatsMatcherTLSTest() override {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
  }

  // Adds counters for 1000 clusters and returns the amount of memory consumed.
  uint64_t memoryConsumedAddingClusterStats() {
    StatNamePool pool(symbol_table_);
    std::vector<StatName> stat_names;
    TestUtil::forEachSampleStat(1000, false, [&pool, &stat_names](absl::string_view name) {
      stat_names.push_back(pool.add(name));
    });

    {
      Memory::TestUtil::MemoryTest memory_test;
      for (StatName stat_name : stat_names) {
        scope_.counterFromStatName(stat_name);
      }
      return memory_test.consumedBytes();
    }
  }
};

TEST_F(StatsMatcherTLSTest, TestNoOpStatImpls) {
  InSequence s;

  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "noop");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  // Testing No-op counters, gauges, histograms which match the prefix "noop".

  // Counter
  Counter& noop_counter = scope_.counterFromString("noop_counter");
  EXPECT_EQ(noop_counter.name(), "");
  EXPECT_EQ(noop_counter.value(), 0);
  noop_counter.add(1);
  EXPECT_EQ(noop_counter.value(), 0);
  noop_counter.inc();
  EXPECT_EQ(noop_counter.value(), 0);
  noop_counter.reset();
  EXPECT_EQ(noop_counter.value(), 0);
  Counter& noop_counter_2 = scope_.counterFromString("noop_counter_2");
  EXPECT_EQ(&noop_counter, &noop_counter_2);
  EXPECT_FALSE(noop_counter.used());      // hardcoded to return false in NullMetricImpl.
  EXPECT_EQ(0, noop_counter.latch());     // hardcoded to 0.
  EXPECT_EQ(0, noop_counter.use_count()); // null counter is contained in ThreadLocalStoreImpl.

  // Gauge
  Gauge& noop_gauge = scope_.gaugeFromString("noop_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(noop_gauge.name(), "");
  EXPECT_EQ(noop_gauge.value(), 0);
  noop_gauge.add(1);
  EXPECT_EQ(noop_gauge.value(), 0);
  noop_gauge.inc();
  EXPECT_EQ(noop_gauge.value(), 0);
  noop_gauge.dec();
  EXPECT_EQ(noop_gauge.value(), 0);
  noop_gauge.set(2);
  EXPECT_EQ(noop_gauge.value(), 0);
  noop_gauge.sub(2);
  EXPECT_EQ(noop_gauge.value(), 0);
  EXPECT_EQ(Gauge::ImportMode::NeverImport, noop_gauge.importMode());
  EXPECT_FALSE(noop_gauge.used());      // null gauge is contained in ThreadLocalStoreImpl.
  EXPECT_EQ(0, noop_gauge.use_count()); // null gauge is contained in ThreadLocalStoreImpl.

  Gauge& noop_gauge_2 = scope_.gaugeFromString("noop_gauge_2", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(&noop_gauge, &noop_gauge_2);

  // TextReadout
  TextReadout& noop_string = scope_.textReadoutFromString("noop_string");
  EXPECT_EQ(noop_string.name(), "");
  EXPECT_EQ("", noop_string.value());
  noop_string.set("hello");
  EXPECT_EQ("", noop_string.value());
  noop_string.set("hello");
  EXPECT_EQ("", noop_string.value());
  noop_string.set("goodbye");
  EXPECT_EQ("", noop_string.value());
  noop_string.set("hello");
  EXPECT_EQ("", noop_string.value());
  TextReadout& noop_string_2 = scope_.textReadoutFromString("noop_string_2");
  EXPECT_EQ(&noop_string, &noop_string_2);

  // Histogram
  Histogram& noop_histogram =
      scope_.histogramFromString("noop_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(noop_histogram.name(), "");
  EXPECT_FALSE(noop_histogram.used());
  EXPECT_EQ(Histogram::Unit::Null, noop_histogram.unit());
  Histogram& noop_histogram_2 =
      scope_.histogramFromString("noop_histogram_2", Histogram::Unit::Unspecified);
  EXPECT_EQ(&noop_histogram, &noop_histogram_2);
}

// We only test the exclusion list -- the inclusion list is the inverse, and both are tested in
// test/common/stats:stats_matcher_test.
TEST_F(StatsMatcherTLSTest, TestExclusionRegex) {
  InSequence s;

  // Expected to alloc lowercase_counter, lowercase_gauge, valid_counter, valid_gauge

  // Will block all stats containing any capital alphanumeric letter.
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->MergeFrom(
      TestUtility::createRegexMatcher(".*[A-Z].*"));
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  // The creation of counters/gauges/histograms which have no uppercase letters should succeed.
  Counter& lowercase_counter = scope_.counterFromString("lowercase_counter");
  EXPECT_EQ(lowercase_counter.name(), "lowercase_counter");
  Gauge& lowercase_gauge = scope_.gaugeFromString("lowercase_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(lowercase_gauge.name(), "lowercase_gauge");
  Histogram& lowercase_histogram =
      scope_.histogramFromString("lowercase_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(lowercase_histogram.name(), "lowercase_histogram");

  TextReadout& lowercase_string = scope_.textReadoutFromString("lowercase_string");
  EXPECT_EQ(lowercase_string.name(), "lowercase_string");
  // And the creation of counters/gauges/histograms which have uppercase letters should fail.
  Counter& uppercase_counter = scope_.counterFromString("UPPERCASE_counter");
  EXPECT_EQ(uppercase_counter.name(), "");
  uppercase_counter.inc();
  EXPECT_EQ(uppercase_counter.value(), 0);
  uppercase_counter.inc();
  EXPECT_EQ(uppercase_counter.value(), 0);

  Gauge& uppercase_gauge = scope_.gaugeFromString("uppercase_GAUGE", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(uppercase_gauge.name(), "");
  uppercase_gauge.inc();
  EXPECT_EQ(uppercase_gauge.value(), 0);
  uppercase_gauge.inc();
  EXPECT_EQ(uppercase_gauge.value(), 0);

  TextReadout& uppercase_string = scope_.textReadoutFromString("uppercase_STRING");
  EXPECT_EQ(uppercase_string.name(), "");
  uppercase_string.set("A STRING VALUE");
  EXPECT_EQ("", uppercase_string.value());

  // Histograms are harder to query and test, so we resort to testing that name() returns the empty
  // string.
  Histogram& uppercase_histogram =
      scope_.histogramFromString("upperCASE_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(uppercase_histogram.name(), "");

  // Adding another exclusion rule -- now we reject not just uppercase stats but those starting with
  // the string "invalid".
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "invalid");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Counter& valid_counter = scope_.counterFromString("valid_counter");
  valid_counter.inc();
  EXPECT_EQ(valid_counter.value(), 1);

  Counter& invalid_counter = scope_.counterFromString("invalid_counter");
  invalid_counter.inc();
  EXPECT_EQ(invalid_counter.value(), 0);

  // But the old exclusion rule still holds.
  Counter& invalid_counter_2 = scope_.counterFromString("also_INVALID_counter");
  invalid_counter_2.inc();
  EXPECT_EQ(invalid_counter_2.value(), 0);

  // And we expect the same behavior from gauges and histograms.
  Gauge& valid_gauge = scope_.gaugeFromString("valid_gauge", Gauge::ImportMode::Accumulate);
  valid_gauge.set(2);
  EXPECT_EQ(valid_gauge.value(), 2);

  Gauge& invalid_gauge_1 = scope_.gaugeFromString("invalid_gauge", Gauge::ImportMode::Accumulate);
  invalid_gauge_1.inc();
  EXPECT_EQ(invalid_gauge_1.value(), 0);

  Gauge& invalid_gauge_2 =
      scope_.gaugeFromString("also_INVALID_gauge", Gauge::ImportMode::Accumulate);
  invalid_gauge_2.inc();
  EXPECT_EQ(invalid_gauge_2.value(), 0);

  Histogram& valid_histogram =
      scope_.histogramFromString("valid_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(valid_histogram.name(), "valid_histogram");

  Histogram& invalid_histogram_1 =
      scope_.histogramFromString("invalid_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(invalid_histogram_1.name(), "");

  Histogram& invalid_histogram_2 =
      scope_.histogramFromString("also_INVALID_histogram", Histogram::Unit::Unspecified);
  EXPECT_EQ(invalid_histogram_2.name(), "");

  TextReadout& valid_string = scope_.textReadoutFromString("valid_string");
  valid_string.set("i'm valid");
  EXPECT_EQ("i'm valid", valid_string.value());

  TextReadout& invalid_string_1 = scope_.textReadoutFromString("invalid_string");
  invalid_string_1.set("nope");
  EXPECT_EQ("", invalid_string_1.value());

  TextReadout& invalid_string_2 = scope_.textReadoutFromString("also_INVLD_string");
  invalid_string_2.set("still no");
  EXPECT_EQ("", invalid_string_2.value());
}

// Rejecting stats of the form "cluster." enables an optimization in the matcher
// infrastructure that performs the rejection without converting from StatName
// to string, obviating the need to memoize the rejection in a set. This saves
// a ton of memory, allowing us to reject thousands of stats without consuming
// memory. Note that the trailing "." is critical so we can compare symbolically.
TEST_F(StatsMatcherTLSTest, RejectPrefixDot) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "cluster."); // Prefix match can be executed symbolically.
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));
  uint64_t mem_consumed = memoryConsumedAddingClusterStats();

  // No memory is consumed at all while rejecting stats from "prefix."
  EXPECT_MEMORY_EQ(mem_consumed, 0);
  EXPECT_MEMORY_LE(mem_consumed, 0);
}

// Repeating the same test but retaining the dot means that the StatsMatcher
// infrastructure requires us remember the rejected StatNames in an ever-growing
// map. That map is needed to avoid taking locks while re-rejecting stats we've
// rejected in the past.
TEST_F(StatsMatcherTLSTest, RejectPrefixNoDot) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "cluster"); // No dot at the end means we have to compare as strings.
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));
  uint64_t mem_consumed = memoryConsumedAddingClusterStats();

  // Memory is consumed at all while rejecting stats from "prefix" in proportion
  // to the number of stat instantiations attempted.
  EXPECT_MEMORY_EQ(mem_consumed, 2936480);
  EXPECT_MEMORY_LE(mem_consumed, 3500000);
}

TEST_F(StatsMatcherTLSTest, DoNotRejectHiddenPrefixExclusion) {
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "cluster.");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Gauge& accumulate_gauge =
      scope_.gaugeFromString("cluster.accumulate_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(accumulate_gauge.name(), "");
  Gauge& hidden_gauge =
      scope_.gaugeFromString("cluster.hidden_gauge", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge.name(), "cluster.hidden_gauge");
}

TEST_F(StatsMatcherTLSTest, DoNotRejectHiddenPrefixInclusive) {
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->mutable_inclusion_list()->add_patterns()->set_prefix(
      "cluster.");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Gauge& accumulate_gauge =
      scope_.gaugeFromString("accumulate_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(accumulate_gauge.name(), "");
  Gauge& hidden_gauge = scope_.gaugeFromString("hidden_gauge", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge.name(), "hidden_gauge");
}

TEST_F(StatsMatcherTLSTest, DoNotRejectHiddenExclusionRegex) {
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->MergeFrom(
      TestUtility::createRegexMatcher(".*"));
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Gauge& accumulate_gauge =
      scope_.gaugeFromString("accumulate_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(accumulate_gauge.name(), "");
  Gauge& hidden_gauge = scope_.gaugeFromString("hidden_gauge", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge.name(), "hidden_gauge");
}

TEST_F(StatsMatcherTLSTest, DoNotRejectHiddenInclusionRegex) {
  envoy::config::metrics::v3::StatsConfig stats_config_;
  // Create inclusion list to only accept names that have at least one capital letter.
  stats_config_.mutable_stats_matcher()->mutable_inclusion_list()->add_patterns()->MergeFrom(
      TestUtility::createRegexMatcher(".*[A-Z].*"));
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Gauge& accumulate_gauge =
      scope_.gaugeFromString("accumulate_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(accumulate_gauge.name(), "");
  Gauge& hidden_gauge = scope_.gaugeFromString("hidden_gauge", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge.name(), "hidden_gauge");
}

TEST_F(StatsMatcherTLSTest, DoNotRejectAllHidden) {
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->set_reject_all(true);
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  Gauge& accumulate_gauge =
      scope_.gaugeFromString("accumulate_gauge", Gauge::ImportMode::Accumulate);
  EXPECT_EQ(accumulate_gauge.name(), "");
  Gauge& hidden_gauge = scope_.gaugeFromString("hidden_gauge", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(hidden_gauge.name(), "hidden_gauge");
}

// Helper: build a StatsMatcherSharedPtr that rejects the given prefix.
static StatsMatcherSharedPtr
makePrefixMatcher(absl::string_view prefix, SymbolTable& symbol_table,
                  Server::Configuration::MockServerFactoryContext& ctx) {
  envoy::config::metrics::v3::StatsConfig cfg;
  cfg.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      std::string(prefix));
  return std::make_shared<StatsMatcherImpl>(cfg, symbol_table, ctx);
}

// Tests per-scope StatsMatcher: scope matcher replaces (not supplements) the
// global store-level matcher for all stats created within that scope.
// Note: the scope matcher operates on the FULL stat name (scope prefix + stat name).
TEST_F(StatsMatcherTLSTest, ScopeMatcherReplacesGlobal) {
  // Global matcher rejects prefix "global_rejected.".
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "global_rejected.");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  // Confirm global rejection works on root scope.
  Counter& global_rejected = scope_.counterFromString("global_rejected.foo");
  EXPECT_EQ(global_rejected.name(), ""); // rejected → null counter

  // Create a scope "scope" with its own matcher that rejects full names starting with
  // "scope.scope_rejected." (i.e. stat "scope_rejected.foo" inside "scope").
  StatsMatcherSharedPtr scope_matcher =
      makePrefixMatcher("scope.scope_rejected.", symbol_table_, context_);
  ScopeSharedPtr my_scope = store_->rootScope()->createScope("scope", false, {}, scope_matcher);

  // Within the scope, "scope_rejected.foo" has full name "scope.scope_rejected.foo" → rejected.
  Counter& scope_rejected = my_scope->counterFromString("scope_rejected.foo");
  EXPECT_EQ(scope_rejected.name(), ""); // rejected by scope matcher

  // Within the scope, "global_rejected.foo" has full name "scope.global_rejected.foo".
  // The scope matcher does NOT reject this (scope replaces global, not supplements it).
  Counter& global_not_rejected = my_scope->counterFromString("global_rejected.foo");
  EXPECT_NE(global_not_rejected.name(), ""); // accepted by scope matcher

  // Counters outside the scope still use the global matcher.
  Counter& out_global_rejected = scope_.counterFromString("global_rejected.bar");
  EXPECT_EQ(out_global_rejected.name(), ""); // rejected by global matcher
}

// Tests that setStatsMatcher on the store does not remove stats from scopes
// that have their own scope-level matcher.
TEST_F(StatsMatcherTLSTest, SetStatsMatcherDoesNotAffectScopeWithOwnMatcher) {
  // Create a scope with its own matcher (rejects "scope.rejected").
  StatsMatcherSharedPtr scope_matcher =
      makePrefixMatcher("scope.rejected", symbol_table_, context_);
  ScopeSharedPtr my_scope = store_->rootScope()->createScope("scope", false, {}, scope_matcher);

  // Create a counter that is accepted by the scope matcher.
  Counter& c = my_scope->counterFromString("accepted.foo");
  EXPECT_NE(c.name(), "");
  c.inc();
  EXPECT_EQ(c.value(), 1);

  // Now apply a global matcher that would reject "scope.accepted.foo".
  stats_config_.mutable_stats_matcher()->mutable_exclusion_list()->add_patterns()->set_prefix(
      "scope");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));

  // The counter should still exist and be usable (scope matcher shields it from global changes).
  EXPECT_EQ(c.value(), 1);
  c.inc();
  EXPECT_EQ(c.value(), 2);
}

// Tests that the scope matcher rejects all stat types (Counter, Gauge, Histogram, TextReadout),
// that HiddenAccumulate gauges bypass the scope matcher, and that child scopes inherit the matcher.
TEST_F(StatsMatcherTLSTest, ScopeMatcherRejectsAllStatTypesAndInheritsToChildren) {
  StatsMatcherSharedPtr scope_matcher =
      makePrefixMatcher("scope.rejected.", symbol_table_, context_);
  ScopeSharedPtr my_scope = store_->rootScope()->createScope("scope", false, {}, scope_matcher);

  // Gauge: rejected stat returns null gauge (empty name, NeverImport).
  Gauge& rejected_gauge = my_scope->gaugeFromString("rejected.g", Gauge::ImportMode::Accumulate);
  EXPECT_EQ("", rejected_gauge.name());
  EXPECT_EQ(Gauge::ImportMode::NeverImport, rejected_gauge.importMode());

  // Gauge: accepted stat is real.
  Gauge& accepted_gauge = my_scope->gaugeFromString("accepted.g", Gauge::ImportMode::Accumulate);
  EXPECT_NE("", accepted_gauge.name());
  accepted_gauge.set(5);
  EXPECT_EQ(5, accepted_gauge.value());

  // HiddenAccumulate gauge is never rejected even if name matches.
  Gauge& hidden_gauge =
      my_scope->gaugeFromString("rejected.hidden", Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ("scope.rejected.hidden", hidden_gauge.name());

  // Histogram: rejected stat returns null histogram (empty name, Unit::Null).
  Histogram& rejected_histogram =
      my_scope->histogramFromString("rejected.h", Histogram::Unit::Unspecified);
  EXPECT_EQ("", rejected_histogram.name());
  EXPECT_EQ(Histogram::Unit::Null, rejected_histogram.unit());

  // Histogram: accepted stat is real.
  Histogram& accepted_histogram =
      my_scope->histogramFromString("accepted.h", Histogram::Unit::Milliseconds);
  EXPECT_NE("", accepted_histogram.name());
  EXPECT_EQ(Histogram::Unit::Milliseconds, accepted_histogram.unit());

  // TextReadout: rejected stat returns null text readout (empty name, value always "").
  TextReadout& rejected_tr = my_scope->textReadoutFromString("rejected.tr");
  EXPECT_EQ("", rejected_tr.name());
  rejected_tr.set("hello");
  EXPECT_EQ("", rejected_tr.value());

  // TextReadout: accepted stat is real.
  TextReadout& accepted_tr = my_scope->textReadoutFromString("accepted.tr");
  EXPECT_NE("", accepted_tr.name());
  accepted_tr.set("world");
  EXPECT_EQ("world", accepted_tr.value());

  // Counter: rejected stat returns null counter (empty name, value always 0).
  Counter& rejected_counter = my_scope->counterFromString("rejected.c");
  EXPECT_EQ("", rejected_counter.name());
  rejected_counter.inc();
  EXPECT_EQ(0, rejected_counter.value());

  // Counter: accepted stat is real.
  Counter& accepted_counter = my_scope->counterFromString("accepted.c");
  EXPECT_NE("", accepted_counter.name());
  accepted_counter.inc();
  EXPECT_EQ(1, accepted_counter.value());

  // Child scope "rejected" has prefix — all its stats are rejected.
  ScopeSharedPtr child_scope = my_scope->createScope("rejected");
  Counter& child_counter = child_scope->counterFromString("c");
  EXPECT_EQ("", child_counter.name());

  // Grandchild also inherits the matcher.
  ScopeSharedPtr grandchild_scope = child_scope->createScope("grandchild");
  Counter& grandchild_counter = grandchild_scope->counterFromString("c");
  EXPECT_EQ("", grandchild_counter.name());
}

// Tests the logic for caching the stats-matcher results, and in particular the
// private impl method checkAndRememberRejection(). That method behaves
// differently depending on whether TLS is enabled or not, so we parameterize
// the test accordingly; GetParam()==true means we want a TLS cache. In either
// case, we should never be calling the stats-matcher rejection logic more than
// once on given stat name.
class RememberStatsMatcherTest : public testing::TestWithParam<bool> {
public:
  RememberStatsMatcherTest()
      : heap_alloc_(symbol_table_), store_(heap_alloc_), scope_(store_.createScope("scope.")) {
    if (GetParam()) {
      store_.initializeThreading(main_thread_dispatcher_, tls_);
    }
  }

  ~RememberStatsMatcherTest() override {
    tls_.shutdownGlobalThreading();
    store_.shutdownThreading();
    tls_.shutdownThread();
  }

  using LookupStatFn = std::function<std::string(const std::string&)>;

  // Helper function to test the rejection cache. The goal here is to use
  // mocks to ensure that we don't call rejects() more than once on any of the
  // stats, even with 5 name-based lookups.
  void testRememberMatcher(const LookupStatFn lookup_stat) {
    InSequence s;

    MockStatsMatcher* matcher = new MockStatsMatcher;
    StatsMatcherPtr matcher_ptr(matcher);
    store_.setStatsMatcher(std::move(matcher_ptr));

    StatNamePool pool(symbol_table_);
    StatsMatcher::FastResult no_fast_rejection = StatsMatcher::FastResult::NoMatch;
    for (int j = 0; j < 5; ++j) {
      EXPECT_CALL(*matcher, fastRejects(pool.add("scope.reject")))
          .WillOnce(Return(no_fast_rejection));
      if (j == 0) {
        EXPECT_CALL(*matcher, slowRejects(no_fast_rejection, pool.add("scope.reject")))
            .WillOnce(Return(true));
      }
      EXPECT_EQ("", lookup_stat("reject"));
      EXPECT_CALL(*matcher, fastRejects(pool.add("scope.ok"))).WillOnce(Return(no_fast_rejection));
      if (j == 0) {
        EXPECT_CALL(*matcher, slowRejects(no_fast_rejection, pool.add("scope.ok")))
            .WillOnce(Return(false));
      }
      EXPECT_EQ("scope.ok", lookup_stat("ok"));
    }
  }

  void testRejectsAll(const LookupStatFn lookup_stat) {
    InSequence s;

    MockStatsMatcher* matcher = new MockStatsMatcher;
    matcher->rejects_all_ = true;
    StatsMatcherPtr matcher_ptr(matcher);
    store_.setStatsMatcher(std::move(matcher_ptr));

    ScopeSharedPtr scope = store_.createScope("scope.");

    StatNamePool pool(symbol_table_);
    for (int j = 0; j < 5; ++j) {
      // Note: zero calls to fastReject() or slowReject() are made, as
      // reject-all should short-circuit.
      EXPECT_EQ("", lookup_stat("reject"));
    }
  }

  void testAcceptsAll(const LookupStatFn lookup_stat) {
    InSequence s;

    auto* matcher = new MockStatsMatcher;
    matcher->accepts_all_ = true;
    StatsMatcherPtr matcher_ptr(matcher);
    store_.setStatsMatcher(std::move(matcher_ptr));
    StatNamePool pool(symbol_table_);

    StatsMatcher::FastResult no_fast_rejection = StatsMatcher::FastResult::NoMatch;
    for (int j = 0; j < 5; ++j) {
      EXPECT_CALL(*matcher, fastRejects(pool.add("scope.ok"))).WillOnce(Return(no_fast_rejection));
      // Note: zero calls to slowReject() are made, as accept-all should short-circuit.
      EXPECT_EQ("scope.ok", lookup_stat("ok"));
    }
  }

  LookupStatFn lookupCounterFn() {
    return [this](const std::string& stat_name) -> std::string {
      return scope_->counterFromString(stat_name).name();
    };
  }

  LookupStatFn lookupGaugeFn() {
    return [this](const std::string& stat_name) -> std::string {
      return scope_->gaugeFromString(stat_name, Gauge::ImportMode::Accumulate).name();
    };
  }

// TODO(jmarantz): restore BoolIndicator tests when https://github.com/envoyproxy/envoy/pull/6280
// is reverted.
#define HAS_BOOL_INDICATOR 0
#if HAS_BOOL_INDICATOR
  LookupStatFn lookupBoolIndicator() {
    return [this](const std::string& stat_name) -> std::string {
      return scope_->boolIndicator(stat_name).name();
    };
  }
#endif

  LookupStatFn lookupHistogramFn() {
    return [this](const std::string& stat_name) -> std::string {
      return scope_->histogramFromString(stat_name, Histogram::Unit::Unspecified).name();
    };
  }

  LookupStatFn lookupTextReadoutFn() {
    return [this](const std::string& stat_name) -> std::string {
      return scope_->textReadoutFromString(stat_name).name();
    };
  }

  SymbolTableImpl symbol_table_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Allocator heap_alloc_;
  ThreadLocalStoreImpl store_;
  ScopeSharedPtr scope_;
};

INSTANTIATE_TEST_SUITE_P(RememberStatsMatcherTest, RememberStatsMatcherTest,
                         testing::ValuesIn({false, true}));

// Tests that the logic for remembering rejected stats works properly, both
// with and without threading.
TEST_P(RememberStatsMatcherTest, CounterRejectOne) { testRememberMatcher(lookupCounterFn()); }

TEST_P(RememberStatsMatcherTest, CounterRejectsAll) { testRejectsAll(lookupCounterFn()); }

TEST_P(RememberStatsMatcherTest, CounterAcceptsAll) { testAcceptsAll(lookupCounterFn()); }

TEST_P(RememberStatsMatcherTest, GaugeRejectOne) { testRememberMatcher(lookupGaugeFn()); }

TEST_P(RememberStatsMatcherTest, GaugeRejectsAll) { testRejectsAll(lookupGaugeFn()); }

TEST_P(RememberStatsMatcherTest, GaugeAcceptsAll) { testAcceptsAll(lookupGaugeFn()); }

#if HAS_BOOL_INDICATOR
TEST_P(RememberStatsMatcherTest, BoolIndicatorRejectOne) {
  testRememberMatcher(lookupBoolIndicator());
}

TEST_P(RememberStatsMatcherTest, BoolIndicatorRejectsAll) { testRejectsAll(lookupBoolIndicator()); }

TEST_P(RememberStatsMatcherTest, BoolIndicatorAcceptsAll) { testAcceptsAll(lookupBoolIndicator()); }
#endif

TEST_P(RememberStatsMatcherTest, HistogramRejectOne) { testRememberMatcher(lookupHistogramFn()); }

TEST_P(RememberStatsMatcherTest, HistogramRejectsAll) { testRejectsAll(lookupHistogramFn()); }

TEST_P(RememberStatsMatcherTest, HistogramAcceptsAll) { testAcceptsAll(lookupHistogramFn()); }

TEST_P(RememberStatsMatcherTest, TextReadoutRejectOne) {
  testRememberMatcher(lookupTextReadoutFn());
}

TEST_P(RememberStatsMatcherTest, TextReadoutRejectsAll) { testRejectsAll(lookupTextReadoutFn()); }

TEST_P(RememberStatsMatcherTest, TextReadoutAcceptsAll) { testAcceptsAll(lookupTextReadoutFn()); }

TEST_F(StatsThreadLocalStoreTest, RemoveRejectedStats) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  Counter& counter = scope_.counterFromString("c1");
  Gauge& gauge = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  Histogram& histogram = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  TextReadout& textReadout = scope_.textReadoutFromString("t1");
  ASSERT_EQ(1, store_->counters().size()); // "c1".
  EXPECT_TRUE(&counter == store_->counters()[0].get() ||
              &counter == store_->counters()[1].get()); // counters() order is non-deterministic.
  ASSERT_EQ(1, store_->gauges().size());
  EXPECT_EQ("g1", store_->gauges()[0]->name());
  ASSERT_EQ(1, store_->histograms().size());
  EXPECT_EQ("h1", store_->histograms()[0]->name());
  ASSERT_EQ(1, store_->textReadouts().size());
  EXPECT_EQ("t1", store_->textReadouts()[0]->name());

  // Will effectively block all stats, and remove all the non-matching stats.
  envoy::config::metrics::v3::StatsConfig stats_config;
  stats_config.mutable_stats_matcher()->mutable_inclusion_list()->add_patterns()->set_exact(
      "no-such-stat");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config, symbol_table_, context_));

  // They can no longer be found.
  EXPECT_EQ(0, store_->counters().size());
  EXPECT_EQ(0, store_->gauges().size());
  EXPECT_EQ(0, store_->histograms().size());
  EXPECT_EQ(0, store_->textReadouts().size());

  // However, referencing the previously allocated stats will not crash.
  counter.inc();
  gauge.inc();
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 42, _));
  histogram.recordValue(42);
  textReadout.set("fortytwo");
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

// Verify that asking for deleted stats by name does not create new copies on
// the allocator.
TEST_F(StatsThreadLocalStoreTest, AskForRejectedStat) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  Counter& counter = scope_.counterFromString("c1");
  Gauge& gauge = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  TextReadout& text_readout = scope_.textReadoutFromString("t1");
  ASSERT_EQ(1, store_->counters().size()); // "c1".
  ASSERT_EQ(1, store_->gauges().size());
  ASSERT_EQ(1, store_->textReadouts().size());

  // Will effectively block all stats, and remove all the non-matching stats.
  envoy::config::metrics::v3::StatsConfig stats_config;
  stats_config.mutable_stats_matcher()->mutable_inclusion_list()->add_patterns()->set_exact(
      "no-such-stat");
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config, symbol_table_, context_));

  // They can no longer be found.
  EXPECT_EQ(0, store_->counters().size());
  EXPECT_EQ(0, store_->gauges().size());
  EXPECT_EQ(0, store_->textReadouts().size());

  // Ask for the rejected stats again by name.
  Counter& counter2 = scope_.counterFromString("c1");
  Gauge& gauge2 = scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  TextReadout& text_readout2 = scope_.textReadoutFromString("t1");

  // Verify we got the same stats.
  EXPECT_EQ(&counter, &counter2);
  EXPECT_EQ(&gauge, &gauge2);
  EXPECT_EQ(&text_readout, &text_readout2);

  // Verify that new stats were not created.
  EXPECT_EQ(0, store_->counters().size());
  EXPECT_EQ(0, store_->gauges().size());
  EXPECT_EQ(0, store_->textReadouts().size());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, NonHotRestartNoTruncation) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  // Allocate a stat greater than the max name length.
  const std::string name_1(MaxStatNameLength + 1, 'A');

  scope_.counterFromString(name_1);

  // This works fine, and we can find it by its long name because heap-stats do not
  // get truncated.
  EXPECT_NE(nullptr, TestUtility::findCounter(*store_, name_1).get());
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

class StatsThreadLocalStoreTestNoFixture : public testing::Test {
protected:
  StatsThreadLocalStoreTestNoFixture()
      : alloc_(symbol_table_), store_(alloc_), scope_(*store_.rootScope()) {
    store_.addSink(sink_);

    // Use a tag producer that will produce tags.
    envoy::config::metrics::v3::StatsConfig stats_config;
    const Stats::TagVector tags_vector;
    store_.setTagProducer(TagProducerImpl::createTagProducer(stats_config, tags_vector).value());
  }

  ~StatsThreadLocalStoreTestNoFixture() override {
    if (threading_enabled_) {
      tls_.shutdownGlobalThreading();
      store_.shutdownThreading();
      tls_.shutdownThread();
    }
  }

  void initThreading() {
    threading_enabled_ = true;
    store_.initializeThreading(main_thread_dispatcher_, tls_);
  }

  static constexpr size_t million_ = 1000 * 1000;

  NiceMock<ThreadLocal::MockInstance> tls_;
  MockSink sink_;
  SymbolTableImpl symbol_table_;
  Allocator alloc_;
  ThreadLocalStoreImpl store_;
  Scope& scope_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  bool threading_enabled_{false};
};

// Tests how much memory is consumed allocating 100k stats.
TEST_F(StatsThreadLocalStoreTestNoFixture, MemoryWithoutTlsRealSymbolTable) {
  Memory::TestUtil::MemoryTest memory_test;
  TestUtil::forEachSampleStat(
      100, true, [this](absl::string_view name) { scope_.counterFromString(std::string(name)); });
  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 688080); // July 2, 2020
  EXPECT_MEMORY_LE(memory_test.consumedBytes(), 0.85 * million_);
}

TEST_F(StatsThreadLocalStoreTestNoFixture, MemoryWithTlsRealSymbolTable) {
  initThreading();
  Memory::TestUtil::MemoryTest memory_test;
  TestUtil::forEachSampleStat(
      100, true, [this](absl::string_view name) { scope_.counterFromString(std::string(name)); });
  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 827616); // Sep 25, 2020
  // The well-known stat names occupy the lowest symbols, shifting these stats
  // to slightly longer encodings.
  EXPECT_MEMORY_LE(memory_test.consumedBytes(), 1.02 * million_);
}

TEST_F(StatsThreadLocalStoreTest, ShuttingDown) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  scope_.counterFromString("c1");
  scope_.gaugeFromString("g1", Gauge::ImportMode::Accumulate);
  scope_.textReadoutFromString("t1");
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  scope_.counterFromString("c2");
  scope_.gaugeFromString("g2", Gauge::ImportMode::Accumulate);
  scope_.textReadoutFromString("t2");

  // We do not keep ref-counts for counters and gauges in the TLS cache, so
  // all these stats should have a ref-count of 2: one for the SharedPtr
  // returned from find*(), and one for the central cache.
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c1").use_count());
  EXPECT_EQ(2L, TestUtility::findGauge(*store_, "g1").use_count());

  // c1, g1, t1 should have a thread local ref, but c2, g2, t2 should not.
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c1").use_count());
  EXPECT_EQ(2L, TestUtility::findGauge(*store_, "g1").use_count());
  EXPECT_EQ(2L, TestUtility::findTextReadout(*store_, "t1").use_count());
  EXPECT_EQ(2L, TestUtility::findCounter(*store_, "c2").use_count());
  EXPECT_EQ(2L, TestUtility::findGauge(*store_, "g2").use_count());
  EXPECT_EQ(2L, TestUtility::findTextReadout(*store_, "t2").use_count());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, MergeDuringShutDown) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
  h1.recordValue(1);

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();

  // Validate that merge callback is called during shutdown and there is no ASSERT.
  bool merge_called = false;
  store_->mergeHistograms([&merge_called]() -> void { merge_called = true; });

  EXPECT_TRUE(merge_called);
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

TEST_F(StatsThreadLocalStoreTest, HistogramDestructionShutdownRace) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  {
    ScopeSharedPtr scope1 = store_->createScope("scope1.");
    scope1->histogramFromString("h1", Histogram::Unit::Unspecified);
  }

  // Run posted tasks so `clearScopesFromCaches()` drops the last reference to h1. h1 is then
  // queued on the histogram deleter or, without deferred stat deletion, deleted after posting the
  // cleanup of its TLS cache entries.
  main_thread_dispatcher_.run(Event::Dispatcher::RunType::NonBlock);

  // Initiate shutdown, which deletes any histograms that are still queued.
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();

  // `ThreadLocalStoreImpl` should destruct cleanly without a `histograms_to_cleanup_.empty()` or
  // `histogram_deleter_.empty()` assert failure.
  tls_.shutdownThread();
}

TEST(ThreadLocalStoreThreadTest, ConstructDestruct) {
  SymbolTableImpl symbol_table;
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");
  NiceMock<ThreadLocal::MockInstance> tls;
  Allocator alloc(symbol_table);
  ThreadLocalStoreImpl store(alloc);

  store.initializeThreading(*dispatcher, tls);
  {
    ScopeSharedPtr scope1 = store.createScope("scope1.");
  }
  tls.shutdownGlobalThreading();
  store.shutdownThreading();
  tls.shutdownThread();
}

// Histogram tests
TEST_F(HistogramTest, BasicSingleHistogramMerge) {
  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());

  expectCallAndAccumulate(h1, 0);
  expectCallAndAccumulate(h1, 43);
  expectCallAndAccumulate(h1, 41);
  expectCallAndAccumulate(h1, 415);
  expectCallAndAccumulate(h1, 2201);
  expectCallAndAccumulate(h1, 3201);
  expectCallAndAccumulate(h1, 125);
  expectCallAndAccumulate(h1, 13);

  EXPECT_EQ(1, validateMerge());
}

TEST_F(HistogramTest, BasicMultiHistogramMerge) {
  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope_.histogramFromString("h2", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("h2", h2.name());

  expectCallAndAccumulate(h1, 1);
  expectCallAndAccumulate(h2, 1);
  expectCallAndAccumulate(h2, 2);

  EXPECT_EQ(2, validateMerge());
}

TEST_F(HistogramTest, MultiHistogramMultipleMerges) {
  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope_.histogramFromString("h2", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("h2", h2.name());

  // Insert one value in to one histogram and validate
  expectCallAndAccumulate(h1, 1);
  EXPECT_EQ(2, validateMerge());

  // Insert value into second histogram and validate that it is merged properly.
  expectCallAndAccumulate(h2, 1);
  EXPECT_EQ(2, validateMerge());

  // Insert more values into both the histograms and validate that it is merged properly.
  expectCallAndAccumulate(h1, 2);
  EXPECT_EQ(2, validateMerge());

  expectCallAndAccumulate(h2, 3);
  EXPECT_EQ(2, validateMerge());

  expectCallAndAccumulate(h2, 2);
  EXPECT_EQ(2, validateMerge());

  // Do not insert any value and validate that intervalSummary is empty for both the histograms and
  // cumulativeSummary has right values.
  EXPECT_EQ(2, validateMerge());
}

TEST_F(HistogramTest, BasicScopeHistogramMerge) {
  ScopeSharedPtr scope1 = store_->createScope("scope1.");

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope1->histogramFromString("h2", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("scope1.h2", h2.name());

  expectCallAndAccumulate(h1, 2);
  expectCallAndAccumulate(h2, 2);
  EXPECT_EQ(2, validateMerge());
}

TEST_F(HistogramTest, BasicHistogramSummaryValidate) {
  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope_.histogramFromString("h2", Histogram::Unit::Unspecified);

  expectCallAndAccumulate(h1, 1);

  EXPECT_EQ(2, validateMerge());

  const std::string h1_expected_summary =
      "P0: 1.05, P25: 1.05, P50: 1.05, P75: 1.05, P90: 1.05, P95: 1.05, "
      "P99: 1.05, P99.5: 1.05, P99.9: 1.05, P100: 1.05";
  const std::string h2_expected_summary =
      "P0: 0, P25: 24.5, P50: 49.5, P75: 74.5, P90: 89.5, P95: 94.5, P99: 98.5, "
      "P99.5: 99.5, P99.9: 99.5, P100: 99.5";

  const std::string h1_expected_buckets =
      "B0.5: 0, B1: 1, B5: 1, B10: 1, B25: 1, B50: 1, B100: 1, B250: 1, "
      "B500: 1, B1000: 1, B2500: 1, B5000: 1, B10000: 1, B30000: 1, B60000: 1, "
      "B300000: 1, B600000: 1, B1.8e+06: 1, B3.6e+06: 1";
  const std::string h2_expected_buckets =
      "B0.5: 1, B1: 2, B5: 6, B10: 11, B25: 26, B50: 51, B100: 100, B250: 100, "
      "B500: 100, B1000: 100, B2500: 100, B5000: 100, B10000: 100, B30000: 100, "
      "B60000: 100, B300000: 100, B600000: 100, B1.8e+06: 100, B3.6e+06: 100";

  for (size_t i = 0; i < 100; ++i) {
    expectCallAndAccumulate(h2, i);
  }

  EXPECT_EQ(2, validateMerge());

  NameHistogramMap name_histogram_map = makeHistogramMap(store_->histograms());
  EXPECT_EQ(h1_expected_summary,
            name_histogram_map["h1"]->cumulativeStatistics().quantileSummary());
  EXPECT_EQ(h2_expected_summary,
            name_histogram_map["h2"]->cumulativeStatistics().quantileSummary());
  EXPECT_EQ(h1_expected_buckets, name_histogram_map["h1"]->cumulativeStatistics().bucketSummary());
  EXPECT_EQ(h2_expected_buckets, name_histogram_map["h2"]->cumulativeStatistics().bucketSummary());
}

// Validates the summary after known value merge in to same histogram.
TEST_F(HistogramTest, BasicHistogramMergeSummary) {
  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);

  for (size_t i = 0; i < 50; ++i) {
    expectCallAndAccumulate(h1, i);
  }
  EXPECT_EQ(1, validateMerge());

  for (size_t i = 50; i < 100; ++i) {
    expectCallAndAccumulate(h1, i);
  }
  EXPECT_EQ(1, validateMerge());

  const std::string expected_summary =
      "P0: 0, P25: 24.5, P50: 49.5, P75: 74.5, P90: 89.5, P95: 94.5, P99: 98.5, "
      "P99.5: 99.5, P99.9: 99.5, P100: 99.5";
  const std::string expected_bucket_summary =
      "B0.5: 1, B1: 2, B5: 6, B10: 11, B25: 26, B50: 51, B100: 100, B250: 100, "
      "B500: 100, B1000: 100, B2500: 100, B5000: 100, B10000: 100, B30000: 100, "
      "B60000: 100, B300000: 100, B600000: 100, B1.8e+06: 100, B3.6e+06: 100";

  NameHistogramMap name_histogram_map = makeHistogramMap(store_->histograms());
  EXPECT_EQ(expected_summary, name_histogram_map["h1"]->cumulativeStatistics().quantileSummary());
  EXPECT_EQ(expected_bucket_summary,
            name_histogram_map["h1"]->cumulativeStatistics().bucketSummary());
}

TEST_F(HistogramTest, BasicHistogramUsed) {
  ScopeSharedPtr scope1 = store_->createScope("scope1.");

  Histogram& h1 = scope_.histogramFromString("h1", Histogram::Unit::Unspecified);
  Histogram& h2 = scope1->histogramFromString("h2", Histogram::Unit::Unspecified);
  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("scope1.h2", h2.name());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
  h1.recordValue(1);

  NameHistogramMap name_histogram_map = makeHistogramMap(store_->histograms());
  EXPECT_FALSE(name_histogram_map["h1"]->used());
  EXPECT_FALSE(name_histogram_map["h2"]->used());

  // Merge the histograms and validate that h1 is considered used.
  store_->mergeHistograms([]() -> void {});
  EXPECT_TRUE(name_histogram_map["h1"]->used());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 2, _));
  h2.recordValue(2);
  EXPECT_FALSE(name_histogram_map["h2"]->used());

  // Merge histograms again and validate that both h1 and h2 are used.
  store_->mergeHistograms([]() -> void {});

  for (const ParentHistogramSharedPtr& histogram : store_->histograms()) {
    EXPECT_TRUE(histogram->used());
  }
}

TEST_F(HistogramTest, ParentHistogramBucketSummaryAndDetail) {
  ScopeSharedPtr scope1 = store_->createScope("scope1.");
  Histogram& histogram = scope_.histogramFromString("histogram", Histogram::Unit::Unspecified);
  store_->mergeHistograms([]() -> void {});
  ASSERT_EQ(1, store_->histograms().size());
  ParentHistogramSharedPtr parent_histogram = store_->histograms()[0];
  EXPECT_EQ("No recorded values", parent_histogram->bucketSummary());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 10, _));
  histogram.recordValue(10);
  store_->mergeHistograms([]() -> void {});
  EXPECT_EQ("B0.5(0,0) B1(0,0) B5(0,0) B10(1,1) B25(1,1) B50(1,1) B100(1,1) "
            "B250(1,1) B500(1,1) B1000(1,1) B2500(1,1) B5000(1,1) B10000(1,1) "
            "B30000(1,1) B60000(1,1) B300000(1,1) B600000(1,1) B1.8e+06(1,1) "
            "B3.6e+06(1,1)",
            parent_histogram->bucketSummary());
  EXPECT_THAT(parent_histogram->detailedTotalBuckets(), UnorderedElementsAre(Bucket{10, 1, 1}));
  EXPECT_THAT(parent_histogram->detailedIntervalBuckets(), UnorderedElementsAre(Bucket{10, 1, 1}));
}

TEST_F(HistogramTest, ForEachHistogram) {
  std::vector<std::reference_wrapper<Histogram>> histograms;

  const size_t num_stats = 11;
  for (size_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = absl::StrCat("histogram.", idx);
    histograms.emplace_back(scope_.histogramFromString(stat_name, Histogram::Unit::Unspecified));
  }
  EXPECT_EQ(histograms.size(), 11);

  size_t num_histograms = 0;
  size_t num_iterations = 0;
  store_->forEachHistogram([&num_histograms](std::size_t size) { num_histograms = size; },
                           [&num_iterations](ParentHistogram&) { ++num_iterations; });
  EXPECT_EQ(num_histograms, 11);
  EXPECT_EQ(num_iterations, 11);

  Histogram& deleted_histogram = histograms[4];

  // Verify that rejecting histograms removes them from the iteration set.
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->set_reject_all(true);
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));
  num_histograms = 0;
  num_iterations = 0;
  store_->forEachHistogram([&num_histograms](std::size_t size) { num_histograms = size; },
                           [&num_iterations](ParentHistogram&) { ++num_iterations; });
  EXPECT_EQ(num_histograms, 0);
  EXPECT_EQ(num_iterations, 0);

  // Verify that we can access the local reference without a crash.
  EXPECT_EQ(deleted_histogram.unit(), Histogram::Unit::Unspecified);
}

TEST_F(HistogramTest, ForEachSinkedHistogram) {
  std::unique_ptr<TestUtil::TestSinkPredicates> test_sink_predicates =
      std::make_unique<TestUtil::TestSinkPredicates>();
  std::vector<std::reference_wrapper<Histogram>> sinked_histograms;
  std::vector<std::reference_wrapper<Histogram>> unsinked_histograms;
  auto scope = store_->rootScope();

  const size_t num_stats = 11;
  // Create some histograms before setting the predicates.
  for (size_t idx = 0; idx < num_stats / 2; ++idx) {
    auto name = absl::StrCat("histogram.", idx);
    StatName stat_name = pool_.add(name);
    //  sink every 3rd stat
    if ((idx + 1) % 3 == 0) {
      test_sink_predicates->add(stat_name);
      sinked_histograms.emplace_back(
          scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));
    } else {
      unsinked_histograms.emplace_back(
          scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));
    }
  }

  store_->setSinkPredicates(std::move(test_sink_predicates));
  auto& sink_predicates = testSinkPredicatesOrDie();

  // Create some histograms after setting the predicates.
  for (size_t idx = num_stats / 2; idx < num_stats; ++idx) {
    auto name = absl::StrCat("histogram.", idx);
    StatName stat_name = pool_.add(name);
    // sink every 3rd stat
    if ((idx + 1) % 3 == 0) {
      sink_predicates.add(stat_name);
      sinked_histograms.emplace_back(
          scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));
    } else {
      unsinked_histograms.emplace_back(
          scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));
    }
  }

  EXPECT_EQ(sinked_histograms.size(), 3);
  EXPECT_EQ(unsinked_histograms.size(), 8);

  size_t num_sinked_histograms = 0;
  size_t num_iterations = 0;
  store_->forEachSinkedHistogram(
      [&num_sinked_histograms](std::size_t size) { num_sinked_histograms = size; },
      [&num_iterations, &sink_predicates](ParentHistogram& histogram) {
        EXPECT_TRUE(sink_predicates.has(histogram.statName()));
        ++num_iterations;
      });
  EXPECT_EQ(num_sinked_histograms, 3);
  EXPECT_EQ(num_iterations, 3);
  // Verify that rejecting histograms removes them from the sink set.
  envoy::config::metrics::v3::StatsConfig stats_config_;
  stats_config_.mutable_stats_matcher()->set_reject_all(true);
  store_->setStatsMatcher(
      std::make_unique<StatsMatcherImpl>(stats_config_, symbol_table_, context_));
  num_sinked_histograms = 0;
  num_iterations = 0;
  store_->forEachSinkedHistogram(
      [&num_sinked_histograms](std::size_t size) { num_sinked_histograms = size; },
      [&num_iterations](ParentHistogram&) { ++num_iterations; });
  EXPECT_EQ(num_sinked_histograms, 0);
  EXPECT_EQ(num_iterations, 0);
}

// Verify that histograms that are not flushed to sinks are merged in the call
// to mergeHistograms
TEST_F(HistogramTest, UnsinkedHistogramsAreMerged) {
  store_->setSinkPredicates(std::make_unique<TestUtil::TestSinkPredicates>());
  auto& sink_predicates = testSinkPredicatesOrDie();
  StatName stat_name = pool_.add("h1");
  sink_predicates.add(stat_name);
  auto scope = store_->rootScope();

  auto& h1 = static_cast<ParentHistogramImpl&>(
      scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));
  stat_name = pool_.add("h2");
  auto& h2 = static_cast<ParentHistogramImpl&>(
      scope->histogramFromStatName(stat_name, Histogram::Unit::Unspecified));

  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("h2", h2.name());
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 5, _));
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 5, _));

  h1.recordValue(5);
  h2.recordValue(5);

  EXPECT_THAT(h1.cumulativeStatistics().bucketSummary(), HasSubstr(" B10: 0,"));
  EXPECT_THAT(h2.cumulativeStatistics().bucketSummary(), HasSubstr(" B10: 0,"));

  // Verify that all the histograms have not been merged yet.
  EXPECT_EQ(h1.used(), false);
  EXPECT_EQ(h2.used(), false);

  store_->mergeHistograms([this, &sink_predicates]() -> void {
    size_t num_iterations = 0;
    size_t num_sinked_histograms = 0;
    store_->forEachSinkedHistogram(
        [&num_sinked_histograms](std::size_t size) { num_sinked_histograms = size; },
        [&num_iterations, &sink_predicates](ParentHistogram& histogram) {
          EXPECT_TRUE(sink_predicates.has(histogram.statName()));
          ++num_iterations;
        });
    EXPECT_EQ(num_sinked_histograms, 1);
    EXPECT_EQ(num_iterations, 1);
  });

  EXPECT_THAT(h1.cumulativeStatistics().bucketSummary(), HasSubstr(" B10: 1,"));
  EXPECT_THAT(h2.cumulativeStatistics().bucketSummary(), HasSubstr(" B10: 1,"));
  EXPECT_EQ(h1.cumulativeStatistics().bucketSummary(), h2.cumulativeStatistics().bucketSummary());

  // Verify that all the histograms have been merged.
  EXPECT_EQ(h1.used(), true);
  EXPECT_EQ(h2.used(), true);
}

class OneWorkerThread : public ThreadLocalRealThreadsMixin, public testing::Test {
protected:
  static constexpr uint32_t NumThreads = 1;
  OneWorkerThread() : ThreadLocalRealThreadsMixin(NumThreads) {}
};

// Reproduces a race-condition between forEachScope and scope deletion. If we
// replace the code in ThreadLocalStoreImpl::forEachScope with this:
//
// SPELLCHECKER(off)
//     Thread::LockGuard lock(lock_);
//     if (f_size != nullptr) {
//       f_size(scopes_.size());
//     }
//     for (auto iter : scopes_) {
//       if (iter.first != default_scope_.get()) {
//         sync_.syncPoint(ThreadLocalStoreImpl::IterateScopeSync);
//       }
//       f_scope(*(iter.first));
//     }
// SPELLCHECKER(on)
//
// then we'll get a fatal exception on a weak_ptr conversion with this test.
TEST_F(OneWorkerThread, DeleteForEachRace) {
  ScopeSharedPtr scope = store_->createScope("scope.");
  std::vector<ConstScopeSharedPtr> scopes;

  store_->sync().enable();
  store_->sync().waitOn(ThreadLocalStoreImpl::DeleteScopeSync);
  store_->sync().waitOn(ThreadLocalStoreImpl::IterateScopeSync);
  auto wait_for_worker = runOnAllWorkers([this, &scopes]() {
    store_->forEachScope(
        nullptr, [&scopes](const Scope& scope) { scopes.push_back(scope.getConstShared()); });
    EXPECT_EQ(1, scopes.size());
  });
  store_->sync().barrierOn(ThreadLocalStoreImpl::IterateScopeSync);
  auto wait_for_main = runOnMain([&scope]() { scope.reset(); });
  store_->sync().barrierOn(ThreadLocalStoreImpl::DeleteScopeSync);
  store_->sync().signal(ThreadLocalStoreImpl::IterateScopeSync);
  wait_for_worker();
  store_->sync().signal(ThreadLocalStoreImpl::DeleteScopeSync);
  wait_for_main();
}

class ClusterShutdownCleanupStarvationTest : public ThreadLocalRealThreadsMixin,
                                             public testing::Test {
protected:
  static constexpr uint32_t NumThreads = 2;

  ClusterShutdownCleanupStarvationTest()
      : ThreadLocalRealThreadsMixin(NumThreads), my_counter_name_(pool_.add("my_counter")),
        my_counter_scoped_name_(pool_.add("scope.my_counter")),
        start_time_(time_system_.monotonicTime()) {}

  void createScopesIncCountersAndCleanup() {
    for (uint32_t i = 0; i < NumScopes; ++i) {
      ScopeSharedPtr scope = store_->createScope("scope.");
      Counter& counter = scope->counterFromStatName(my_counter_name_);
      counter.inc();
    }
  }

  void createScopesIncCountersAndCleanupAllThreads() {
    runOnAllWorkersBlocking([this]() { createScopesIncCountersAndCleanup(); });
  }

  std::chrono::seconds elapsedTime() {
    return std::chrono::duration_cast<std::chrono::seconds>(time_system_.monotonicTime() -
                                                            start_time_);
  }

  Event::TestRealTimeSystem time_system_;
  StatName my_counter_name_;
  StatName my_counter_scoped_name_;
  MonotonicTime start_time_;
};

// Tests the scenario where a cluster and stat are allocated in multiple
// concurrent threads, but after each round of allocation/free we post() an
// empty callback to main to ensure that cross-scope thread cleanups complete.
// In this test, we don't expect the use-count of the stat to get very high.
TEST_F(ClusterShutdownCleanupStarvationTest, TwelveThreadsWithBlockade) {
  for (uint32_t i = 0; i < NumIters && elapsedTime() < std::chrono::seconds(5); ++i) {
    createScopesIncCountersAndCleanupAllThreads();

    // First, wait for the main-dispatcher to initiate the cross-thread TLS cleanup.
    mainDispatchBlock();

    // Next, wait for all the worker threads to complete their TLS cleanup.
    tlsBlock();

    // Finally, wait for the final central-cache cleanup, which occurs on the main thread.
    mainDispatchBlock();

    // Here we show that the counter cleanups have finished, because the use-count is 1.
    CounterSharedPtr counter =
        alloc_.makeCounter(my_counter_scoped_name_, StatName(), StatNameTagVector{});
    EXPECT_EQ(1, counter->use_count()) << "index=" << i;
  }
}

// In this test, we don't run the main-callback post() in between each
// iteration, and we use a thread synchronizer to block the cross-thread
// cleanup. Thus no stat references in the caches get freed and the use_count()
// grows without bound.
TEST_F(ClusterShutdownCleanupStarvationTest, TwelveThreadsWithoutBlockade) {
  store_->sync().enable();
  store_->sync().waitOn(ThreadLocalStoreImpl::MainDispatcherCleanupSync);
  for (uint32_t i = 0; i < NumIters && elapsedTime() < std::chrono::seconds(5); ++i) {
    createScopesIncCountersAndCleanupAllThreads();
    // As we have blocked the main dispatcher cleanup function above, nothing
    // gets cleaned up and use-counts grow without bound as we recreate scopes,
    // recreating the same counter in each one.

    // Compute the use-count of one of the counters. This shows that by blocking
    // the main-dispatcher cleanup thread, the use-counts grow without bound.
    // We set our parameters so we attempt to exceed a use-count of 64k when
    // running the test: NumScopes*NumThreads*NumIters == 70000, We use a timer
    // so we don't time out on asan/tsan tests, In opt builds this test takes
    // less than a second, and in fastbuild it takes less than 5.
    CounterSharedPtr counter =
        alloc_.makeCounter(my_counter_scoped_name_, StatName(), StatNameTagVector{});
    uint32_t use_count = counter->use_count() - 1; // Subtract off this instance.
    EXPECT_EQ((i + 1) * NumScopes * NumThreads, use_count);
  }
  EXPECT_EQ(70000, NumThreads * NumScopes * NumIters);
  store_->sync().signal(ThreadLocalStoreImpl::MainDispatcherCleanupSync);
}

class HistogramThreadTest : public ThreadLocalRealThreadsMixin, public testing::Test {
protected:
  using Bucket = ParentHistogram::Bucket;
  static constexpr uint32_t NumThreads = 10;

  HistogramThreadTest() : ThreadLocalRealThreadsMixin(NumThreads) {}

  void mergeHistograms() {
    BlockingBarrier blocking_barrier(1);
    runOnMainBlocking([this, &blocking_barrier]() {
      store_->mergeHistograms(blocking_barrier.decrementCountFn());
    });
  }

  uint32_t numTlsHistograms() {
    uint32_t num;
    {
      BlockingBarrier blocking_barrier(1);
      runOnMainBlocking([this, &num, &blocking_barrier]() {
        ThreadLocalStoreTestingPeer::numTlsHistograms(*store_,
                                                      [&num, &blocking_barrier](uint32_t num_hist) {
                                                        num = num_hist;
                                                        blocking_barrier.decrementCount();
                                                      });
      });
    }
    return num;
  }

  // Executes a function on every worker thread dispatcher.
  void foreachThread(const std::function<void()>& fn) {
    runOnAllWorkersBlocking([&fn]() { fn(); });
  }

  // Runs the main dispatcher until every released histogram has been deleted and the cleanup of
  // its TLS cache entries has been posted to the workers, so that cleanup runs ahead of anything
  // the test later sends through the main thread.
  void waitForHistogramDeletes() {
    do {
      mainDispatchBlock();
    } while (!store_->histograms().empty() ||
             ThreadLocalStoreTestingPeer::histogramDeletesPending(*store_));
  }
};

TEST_F(HistogramThreadTest, FirstRecordOnEachWorkerSkipsTagExtraction) {
  auto producer = std::make_unique<CountingTagProducer>();
  const auto& counting = *producer;
  store_->setTagProducer(std::move(producer));
  Histogram* histogram = nullptr;
  runOnMainBlocking([&]() {
    histogram = &scope_.histogramFromString("vhost.foo.vcluster.bar.h", Histogram::Unit::Bytes);
  });
  ASSERT_EQ(1, counting.calls_);
  foreachThread([&]() {
    histogram->recordValue(42);
    const auto local =
        ThreadLocalStoreTestingPeer::findTlsHistogram(*store_, histogram->statName());
    ASSERT_NE(nullptr, local);
    EXPECT_EQ(histogram->tagExtractedStatName(), local->tagExtractedStatName());
    EXPECT_EQ(histogram->tags(), local->tags());
  });
  EXPECT_EQ(1, counting.calls_);
  mergeHistograms();
  ASSERT_EQ(1, store_->histograms().size());
  EXPECT_EQ(NumThreads, store_->histograms()[0]->cumulativeStatistics().sampleCount());
}

TEST_F(HistogramThreadTest, MakeHistogramsAndRecordValues) {
  foreachThread([this]() {
    Histogram& histogram = scope_.histogramFromString("my_hist", Histogram::Unit::Unspecified);
    histogram.recordValue(42);
  });

  mergeHistograms();

  auto histograms = store_->histograms();
  ASSERT_EQ(1, histograms.size());
  ParentHistogramSharedPtr hist = histograms[0];
  EXPECT_THAT(hist->bucketSummary(),
              HasSubstr(absl::StrCat(" B25(0,0) B50(", NumThreads, ",", NumThreads, ") ")));
}

TEST_F(HistogramThreadTest, MergeWithMostlyEmptyTlsHistograms) {
  std::atomic<uint32_t> recorded{0};
  foreachThread([this, &recorded]() {
    Histogram& histogram = scope_.histogramFromString("my_hist", Histogram::Unit::Unspecified);
    if (recorded.fetch_add(1) == 0) {
      histogram.recordValue(42);
    }
  });

  mergeHistograms();

  auto histograms = store_->histograms();
  ASSERT_EQ(1, histograms.size());
  EXPECT_THAT(histograms[0]->bucketSummary(), HasSubstr(" B50(1,1) "));
}

TEST_F(HistogramThreadTest, MergeDisjointBucketsAcrossTlsHistograms) {
  std::atomic<uint32_t> thread_index{0};
  foreachThread([this, &thread_index]() {
    Histogram& histogram = scope_.histogramFromString("my_hist", Histogram::Unit::Unspecified);
    const uint32_t index = thread_index.fetch_add(1);
    if (index < 2) {
      histogram.recordValue(index == 0 ? 42 : 100);
    }
  });

  mergeHistograms();

  auto histograms = store_->histograms();
  ASSERT_EQ(1, histograms.size());
  EXPECT_THAT(histograms[0]->detailedIntervalBuckets(),
              UnorderedElementsAre(Bucket{42, 1, 1}, Bucket{100, 10, 1}));
}

TEST_F(HistogramThreadTest, ScopeOverlap) {
  // Creating two scopes with the same name gets you two distinct scope objects.
  ScopeSharedPtr scope1 = store_->createScope("scope.");
  ScopeSharedPtr scope2 = store_->createScope("scope.");
  EXPECT_NE(scope1, scope2);

  EXPECT_EQ(0, store_->histograms().size());
  EXPECT_EQ(0, numTlsHistograms());

  // Histograms created in the two same-named scopes will be the same objects.
  foreachThread([&scope1, &scope2]() {
    Histogram& histogram = scope1->histogramFromString("histogram", Histogram::Unit::Unspecified);
    EXPECT_EQ(&histogram, &scope2->histogramFromString("histogram", Histogram::Unit::Unspecified));
    histogram.recordValue(100);
  });

  mergeHistograms();

  // Verify that we have the expected number of TLS histograms since we accessed
  // the histogram on every thread.
  std::vector<ParentHistogramSharedPtr> histograms = store_->histograms();
  ASSERT_EQ(1, histograms.size());
  EXPECT_EQ(NumThreads, numTlsHistograms());

  // There's no convenient API to pull data out of the histogram, except as
  // a string. This expectation captures the bucket transition to indicate
  // 0 samples at less than 100, and 10 between 100 and 249 inclusive.
  EXPECT_THAT(histograms[0]->bucketSummary(),
              HasSubstr(absl::StrCat(" B100(10,10) B250(", NumThreads, ",", NumThreads, ") ")));

  // The histogram was created in scope1, which can now be destroyed. But the
  // histogram is kept alive by scope2.
  scope1.reset();
  histograms = store_->histograms();
  EXPECT_EQ(1, histograms.size());
  EXPECT_EQ(NumThreads, numTlsHistograms());

  // We can continue to accumulate samples at the scope2's view of the same
  // histogram, and they will combine with the existing data, despite the
  // fact that scope1 has been deleted.
  foreachThread([&scope2]() {
    Histogram& histogram = scope2->histogramFromString("histogram", Histogram::Unit::Unspecified);
    histogram.recordValue(300);
  });

  mergeHistograms();

  // Shows the bucket summary with 10 samples at >=100, and 20 at >=250.
  EXPECT_THAT(histograms[0]->bucketSummary(),
              HasSubstr(absl::StrCat(" B100(0,10) B250(0,", NumThreads, ") B500(", NumThreads, ",",
                                     2 * NumThreads, ") ")));

  // Now clear everything, synchronize the system by calling mergeHistograms(), and wait for the
  // histogram's deletion and the cleanup of its TLS cache entries. There should be no more
  // ParentHistograms or TlsHistograms.
  scope2.reset();
  histograms.clear();
  mergeHistograms();
  waitForHistogramDeletes();

  EXPECT_EQ(0, store_->histograms().size());
  EXPECT_EQ(0, numTlsHistograms());

  shutdownThreading();
  scope_.histogramFromString("histogram_after_shutdown", Histogram::Unit::Unspecified);
}

class TestSinkPredicates : public Stats::SinkPredicates {
public:
  bool includeCounter(const Stats::Counter&) override { return (++num_counters_) % 10 == 0; }
  bool includeGauge(const Stats::Gauge&) override { return (++num_gauges_) % 10 == 0; }
  bool includeTextReadout(const Stats::TextReadout&) override {
    return (++num_text_readouts_) % 10 == 0;
  }
  bool includeHistogram(const Stats::Histogram&) override { return false; }

private:
  size_t num_counters_ = 0;
  size_t num_gauges_ = 0;
  size_t num_text_readouts_ = 0;
};

TEST_F(StatsThreadLocalStoreTest, SetSinkPredicates) {
  constexpr int num_stats = 20;
  static constexpr int expected_sinked_stats = 2; // 10% of 20.
  StatNamePool pool(store_->symbolTable());

  store_->setSinkPredicates(std::make_unique<TestSinkPredicates>());

  // Create counters
  for (uint64_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = pool.add(absl::StrCat("counter.", idx));
    scope_.counterFromStatName(stat_name).inc();
  }
  // Create gauges
  for (uint64_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = pool.add(absl::StrCat("gauge.", idx));
    scope_.gaugeFromStatName(stat_name, Stats::Gauge::ImportMode::NeverImport).set(idx);
  }

  // Create text readouts
  for (uint64_t idx = 0; idx < num_stats; ++idx) {
    auto stat_name = pool.add(absl::StrCat("text_readout.", idx));
    scope_.textReadoutFromStatName(stat_name).set(store_->symbolTable().toString(stat_name));
  }

  uint32_t num_sinked_counters = 0, num_sinked_gauges = 0, num_sinked_text_readouts = 0;
  auto check_expected_size = [](size_t size) { EXPECT_EQ(expected_sinked_stats, size); };

  store_->forEachSinkedCounter(check_expected_size,
                               [&num_sinked_counters](Counter&) { ++num_sinked_counters; });
  EXPECT_EQ(expected_sinked_stats, num_sinked_counters);

  store_->forEachSinkedGauge(check_expected_size,
                             [&num_sinked_gauges](Gauge&) { ++num_sinked_gauges; });
  EXPECT_EQ(expected_sinked_stats, num_sinked_gauges);

  store_->forEachSinkedTextReadout(check_expected_size, [&num_sinked_text_readouts](TextReadout&) {
    ++num_sinked_text_readouts;
  });
  EXPECT_EQ(expected_sinked_stats, num_sinked_text_readouts);
}

TEST(ThreadLocalStoreTagsModeTest, DottedClusterNameAndResponseCodeInEachMode) {
  for (const bool explicit_tags : {false, true}) {
    SymbolTableImpl symbol_table;
    Allocator alloc(symbol_table);
    ThreadLocalStoreImpl store(alloc);
    store.setTagProducer(TagProducerImpl::createTagProducer({}, {}).value());
    store.setUseExplicitTags(explicit_tags);
    ScopeSharedPtr scope = store.createScopeWithTaggedName(
        "cluster", {TagStringView{"envoy.cluster_name", "backend.default.svc"}},
        "cluster.backend.default.svc.");
    Counter& cx_total = scope->counterFromString("upstream_cx_total");
    Counter& rq_503 = scope->counterFromString("upstream_rq_503");
    EXPECT_EQ("cluster.backend.default.svc.upstream_cx_total", cx_total.name());
    EXPECT_EQ("cluster.backend.default.svc.upstream_rq_503", rq_503.name());
    if (explicit_tags) {
      EXPECT_EQ("cluster.upstream_cx_total", cx_total.tagExtractedName());
      EXPECT_THAT(cx_total.tags(), ElementsAre(Tag{"envoy.cluster_name", "backend.default.svc"}));
      // No regex runs on a stat with scope tags, so the response code stays in the name.
      EXPECT_EQ("cluster.upstream_rq_503", rq_503.tagExtractedName());
      EXPECT_THAT(rq_503.tags(), ElementsAre(Tag{"envoy.cluster_name", "backend.default.svc"}));
    } else {
      EXPECT_EQ("cluster.default.svc.upstream_cx_total", cx_total.tagExtractedName());
      EXPECT_THAT(cx_total.tags(), ElementsAre(Tag{"envoy.cluster_name", "backend"}));
      EXPECT_EQ("cluster.default.svc.upstream_rq", rq_503.tagExtractedName());
      EXPECT_THAT(rq_503.tags(), UnorderedElementsAre(Tag{"envoy.cluster_name", "backend"},
                                                      Tag{"envoy.response_code", "503"}));
    }
  }
}

// Exercises the explicit-tags logic of the thread-local store, enabled via setUseExplicitTags().
class ThreadLocalStoreExplicitTagsTest : public testing::Test {
public:
  ThreadLocalStoreExplicitTagsTest()
      : alloc_(symbol_table_), store_(std::make_unique<ThreadLocalStoreImpl>(alloc_)),
        pool_(symbol_table_), scope_(*store_->rootScope()) {
    store_->setUseExplicitTags(true);
  }
  ~ThreadLocalStoreExplicitTagsTest() override {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
    tls_.shutdownThread();
  }

  StatName makeStatName(absl::string_view name) { return pool_.add(name); }

  SymbolTableImpl symbol_table_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Allocator alloc_;
  ThreadLocalStoreImplPtr store_;
  StatNamePool pool_;
  Scope& scope_;
};

// The explicit `tagged_name` controls the flat stat name while name_tags are still recorded;
// `name` yields the tag-extracted name.
TEST_F(ThreadLocalStoreExplicitTagsTest, CounterNameAndNameTags) {
  StatNameTagVector name_tags{{makeStatName("cluster_name"), makeStatName("foo")}};
  Counter& c =
      scope_.counterFromTaggedName(makeStatName("cluster.upstream_rq"), StatNameTagSpan(name_tags),
                                   makeStatName("cluster.foo.up"));
  EXPECT_EQ("cluster.foo.up", c.name());
  EXPECT_EQ("cluster.upstream_rq", c.tagExtractedName());
  ASSERT_EQ(1, c.tags().size());
  EXPECT_EQ("cluster_name", c.tags()[0].name_);
  EXPECT_EQ("foo", c.tags()[0].value_);

  // The flat name is the cache key: looking it up returns the same counter.
  CounterOptConstRef found = scope_.findCounter(c.statName());
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(&c, &found.ref());
}

// A child scope created with name_tags + an explicit tagged_name propagates the tag to child stats
// and interleaves the tag value without double-counting.
TEST_F(ThreadLocalStoreExplicitTagsTest, ScopeTagsPropagate) {
  StatNameTagVector name_tags{{makeStatName("cluster_name"), makeStatName("foo")}};
  ScopeSharedPtr cluster_scope = scope_.scopeFromTaggedName(
      makeStatName("cluster"), StatNameTagSpan(name_tags), makeStatName("cluster.foo"));
  EXPECT_EQ("cluster.foo", symbol_table_.toString(cluster_scope->prefix()));

  Counter& c = cluster_scope->counterFromStatName(makeStatName("upstream_rq"));
  EXPECT_EQ("cluster.foo.upstream_rq", c.name());
  EXPECT_EQ("cluster.upstream_rq", c.tagExtractedName());
  ASSERT_EQ(1, c.tags().size());
  EXPECT_EQ("cluster_name", c.tags()[0].name_);
  EXPECT_EQ("foo", c.tags()[0].value_);

  Gauge& g = cluster_scope->gaugeFromTaggedName(makeStatName("active"), std::nullopt, StatName(),
                                                Gauge::ImportMode::Accumulate);
  EXPECT_EQ("cluster.foo.active", g.name());
  EXPECT_EQ("cluster.active", g.tagExtractedName());
  ASSERT_EQ(1, g.tags().size());
}

// The legacy createScope/counter APIs still work on a explicit-tags scope.
TEST_F(ThreadLocalStoreExplicitTagsTest, LegacyScopeApiStillWorks) {
  ScopeSharedPtr child = scope_.createScope("a.b");
  Counter& c = child->counterFromString("c");
  EXPECT_EQ("a.b.c", c.name());
  EXPECT_EQ("a.b.c", c.tagExtractedName());
  EXPECT_EQ(0, c.tags().size());
}

// The string_view createScope interns its name_tags and tagged_name and propagates the tag to child
// stats, exercising the TagStringViewSpan path.
TEST_F(ThreadLocalStoreExplicitTagsTest, CreateScopeWithTagStringViews) {
  std::vector<TagStringView> name_tags{{"cluster_name", "foo"}};
  ScopeSharedPtr cluster_scope =
      scope_.createScopeWithTaggedName("cluster", name_tags, "cluster.foo");
  EXPECT_EQ("cluster.foo", symbol_table_.toString(cluster_scope->prefix()));

  Counter& c = cluster_scope->counterFromString("upstream_rq");
  EXPECT_EQ("cluster.foo.upstream_rq", c.name());
  EXPECT_EQ("cluster.upstream_rq", c.tagExtractedName());
  ASSERT_EQ(1, c.tags().size());
  EXPECT_EQ("cluster_name", c.tags()[0].name_);
  EXPECT_EQ("foo", c.tags()[0].value_);
}

// The merged-stat creation methods on a tag-aware scope route through the tag-aware API and
// retain the supplied metadata, including the explicit flat name as the cache key.
TEST_F(ThreadLocalStoreExplicitTagsTest, MergedStatNameHonorsSuppliedTags) {
  StatNameTagVector tags{{makeStatName("source"), makeStatName("svc-a")}};
  Counter& counter = scope_.counterFromMergedStatName(
      makeStatName("custom.rq.source.svc-a"), makeStatName("custom.rq"), StatNameTagSpan(tags));
  EXPECT_EQ("custom.rq.source.svc-a", counter.name());
  EXPECT_EQ("custom.rq", counter.tagExtractedName());
  ASSERT_EQ(1, counter.tags().size());
  EXPECT_EQ("source", counter.tags()[0].name_);
  EXPECT_EQ("svc-a", counter.tags()[0].value_);
  EXPECT_TRUE(counter.noTagExtraction());

  Gauge& gauge = scope_.gaugeFromMergedStatName(
      makeStatName("custom.active.source.svc-a"), makeStatName("custom.active"),
      StatNameTagSpan(tags), Gauge::ImportMode::Accumulate);
  EXPECT_EQ("custom.active.source.svc-a", gauge.name());
  EXPECT_EQ("custom.active", gauge.tagExtractedName());
  ASSERT_EQ(1, gauge.tags().size());
  EXPECT_TRUE(gauge.noTagExtraction());

  // Empty tags fall back to name-derived creation keyed by the flat name.
  Counter& untagged = scope_.counterFromMergedStatName(makeStatName("plain.counter"),
                                                       makeStatName("plain.counter"), std::nullopt);
  EXPECT_EQ("plain.counter", untagged.name());
  EXPECT_TRUE(untagged.tags().empty());
  EXPECT_FALSE(untagged.noTagExtraction());
  Gauge& untagged_gauge =
      scope_.gaugeFromMergedStatName(makeStatName("plain.gauge"), makeStatName("plain.gauge"),
                                     std::nullopt, Gauge::ImportMode::Accumulate);
  EXPECT_EQ("plain.gauge", untagged_gauge.name());
}

// Covers histogramFromStatName and textReadoutFromStatName in explicit-tags mode when the scope
// carries inherited tags: the tag propagates as metadata and the prefix interleaves the value.
TEST_F(ThreadLocalStoreExplicitTagsTest, HistogramAndTextReadoutTagsPropagate) {
  StatNameTagVector name_tags{{makeStatName("cluster_name"), makeStatName("foo")}};
  ScopeSharedPtr cluster_scope = scope_.scopeFromTaggedName(
      makeStatName("cluster"), StatNameTagSpan(name_tags), makeStatName("cluster.foo"));

  Histogram& h = cluster_scope->histogramFromTaggedName(makeStatName("rq_time"), std::nullopt,
                                                        StatName(), Histogram::Unit::Unspecified);
  EXPECT_EQ("cluster.foo.rq_time", h.name());
  EXPECT_EQ("cluster.rq_time", h.tagExtractedName());
  ASSERT_EQ(1, h.tags().size());
  EXPECT_EQ("foo", h.tags()[0].value_);

  TextReadout& t =
      cluster_scope->textReadoutFromTaggedName(makeStatName("version"), std::nullopt, StatName());
  EXPECT_EQ("cluster.foo.version", t.name());
  EXPECT_EQ("cluster.version", t.tagExtractedName());
  ASSERT_EQ(1, t.tags().size());
  EXPECT_EQ("foo", t.tags()[0].value_);
}

// Exercises the backward-compat branches in the legacy ScopeImpl (use_explicit_tags=false): when
// the new explicit-tags createScope / scopeFromStatName / *FromStatName APIs are called with
// non-empty `tagged_name`, the legacy path uses `tagged_name` as the scope/stat name and drops the
// tags.
TEST_F(StatsThreadLocalStoreTest, LegacyScopeBackwardCompatWithExplicitArgs) {
  StatNamePool pool(symbol_table_);

  // Counter: explicit `tagged_name` overrides `name`; tag metadata is dropped.
  StatNameTagVector tags{{pool.add("cluster_name"), pool.add("foo")}};
  Counter& c = scope_.counterFromTaggedName(pool.add("upstream_rq"), StatNameTagSpan(tags),
                                            pool.add("upstream_rq.cluster_name.foo"));
  EXPECT_EQ("upstream_rq.cluster_name.foo", c.name());
  // Tag extraction runs against the flat name on the legacy path; well-known tags may still match.
  EXPECT_EQ(0, c.tags().size());

  // Gauge/histogram/text-readout behave the same as counter on the legacy path: a non-empty
  // tagged_name overrides `name` and the tags are dropped. Covers the backward-compat branch of
  // each *FromTaggedName method.
  Gauge& g = scope_.gaugeFromTaggedName(pool.add("active"), StatNameTagSpan(tags),
                                        pool.add("active.cluster_name.foo"),
                                        Gauge::ImportMode::Accumulate);
  EXPECT_EQ("active.cluster_name.foo", g.name());
  EXPECT_EQ(0, g.tags().size());

  Histogram& h = scope_.histogramFromTaggedName(pool.add("latency"), StatNameTagSpan(tags),
                                                pool.add("latency.cluster_name.foo"),
                                                Histogram::Unit::Milliseconds);
  EXPECT_EQ("latency.cluster_name.foo", h.name());
  EXPECT_EQ(0, h.tags().size());

  TextReadout& t = scope_.textReadoutFromTaggedName(pool.add("version"), StatNameTagSpan(tags),
                                                    pool.add("version.cluster_name.foo"));
  EXPECT_EQ("version.cluster_name.foo", t.name());
  EXPECT_EQ(0, t.tags().size());

  // createScope: explicit (non-empty) tagged_name overrides `name`; tags are dropped.
  std::vector<TagStringView> sv_tags{{"cluster_name", "foo"}};
  ScopeSharedPtr child = scope_.createScopeWithTaggedName("cluster", sv_tags, "svc.foo");
  Counter& c2 = child->counterFromString("rq");
  EXPECT_EQ("svc.foo.rq", c2.name());
  EXPECT_EQ(0, c2.tags().size());

  // scopeFromStatName: explicit tagged_name overrides `name`; tags are dropped.
  StatNameTagVector sn_tags{{pool.add("name"), pool.add("foo")}};
  ScopeSharedPtr child2 =
      scope_.scopeFromTaggedName(pool.add("svc"), StatNameTagSpan(sn_tags), pool.add("svc2.foo"));
  Counter& c3 = child2->counterFromString("rq");
  EXPECT_EQ("svc2.foo.rq", c3.name());
  EXPECT_EQ(0, c3.tags().size());
}

// Legacy ScopeImpl stat-creation matrix. For (with/without name_tags) x (with/without tagged_name),
// verify the resulting stat name, tagExtractedName, and tags. The legacy scope:
// - When tagged_name is empty: joins parent prefix + name (+ tag values, if name_tags present).
// - When tagged_name is non-empty: uses tagged_name as both flat and canonical name; drops tags.
TEST_F(StatsThreadLocalStoreTest, LegacyStatCreationMatrix) {
  StatNamePool pool(symbol_table_);
  ScopeSharedPtr child = scope_.createScope("svc");

  // No name_tags, no tagged_name. The flat name is parent_prefix + name; tag extraction runs on
  // the flat name (no well-known match here, so tagExtractedName == name).
  Counter& c1 = child->counterFromTaggedName(pool.add("rq"), std::nullopt, StatName());
  EXPECT_EQ("svc.rq", c1.name());
  EXPECT_EQ("svc.rq", c1.tagExtractedName());
  EXPECT_EQ(0, c1.tags().size());

  // With name_tags, no tagged_name. The flat name appends ".<tag_name>.<tag_value>"; the explicit
  // name_tags are recorded as metadata (no re-extraction).
  StatNameTagVector tags{{pool.add("k"), pool.add("v")}};
  Counter& c2 = child->counterFromTaggedName(pool.add("active"), StatNameTagSpan(tags), StatName());
  EXPECT_EQ("svc.active.k.v", c2.name());
  EXPECT_EQ("svc.active", c2.tagExtractedName());
  ASSERT_EQ(1, c2.tags().size());
  EXPECT_EQ("k", c2.tags()[0].name_);
  EXPECT_EQ("v", c2.tags()[0].value_);

  // No name_tags, with tagged_name. The legacy backward-compat shim treats tagged_name as both
  // canonical and flat; tag extraction then runs on the flat name.
  Counter& c3 =
      child->counterFromTaggedName(pool.add("rx"), std::nullopt, pool.add("rx.with.dots"));
  EXPECT_EQ("svc.rx.with.dots", c3.name());
  EXPECT_EQ("svc.rx.with.dots", c3.tagExtractedName());
  EXPECT_EQ(0, c3.tags().size());

  // With name_tags + tagged_name. The shim drops the tags; tagged_name wins.
  Counter& c4 =
      child->counterFromTaggedName(pool.add("tx"), StatNameTagSpan(tags), pool.add("tx.flat"));
  EXPECT_EQ("svc.tx.flat", c4.name());
  EXPECT_EQ("svc.tx.flat", c4.tagExtractedName());
  EXPECT_EQ(0, c4.tags().size());
}

// Legacy ScopeImpl scope-creation matrix. The legacy scope only knows about a flat prefix:
// tagged_name (when non-empty) replaces `name`; name_tags are always dropped.
TEST_F(StatsThreadLocalStoreTest, LegacyScopeCreationMatrix) {
  StatNamePool pool(symbol_table_);

  // No name_tags, no tagged_name: name is used directly as the child scope prefix.
  ScopeSharedPtr s1 = scope_.scopeFromTaggedName(pool.add("a"), StatNameTagSpan{}, StatName());
  EXPECT_EQ("a", symbol_table_.toString(s1->prefix()));
  EXPECT_EQ("a.c", s1->counterFromString("c").name());

  // With name_tags, no tagged_name: tags are dropped, name is used as the prefix.
  StatNameTagVector tags{{pool.add("k"), pool.add("v")}};
  ScopeSharedPtr s2 = scope_.scopeFromTaggedName(pool.add("b"), StatNameTagSpan(tags), StatName());
  EXPECT_EQ("b", symbol_table_.toString(s2->prefix()));
  Counter& s2c = s2->counterFromString("c");
  EXPECT_EQ("b.c", s2c.name());
  EXPECT_EQ(0, s2c.tags().size());

  // No name_tags, with tagged_name: tagged_name replaces name, becomes the child prefix.
  ScopeSharedPtr s3 = scope_.scopeFromTaggedName(pool.add("d"), StatNameTagSpan{}, pool.add("d.x"));
  EXPECT_EQ("d.x", symbol_table_.toString(s3->prefix()));
  EXPECT_EQ("d.x.c", s3->counterFromString("c").name());

  // With name_tags + tagged_name: same as above, tags dropped.
  ScopeSharedPtr s4 =
      scope_.scopeFromTaggedName(pool.add("e"), StatNameTagSpan(tags), pool.add("e.y"));
  EXPECT_EQ("e.y", symbol_table_.toString(s4->prefix()));
  EXPECT_EQ("e.y.c", s4->counterFromString("c").name());
}

// Explicit-tags stat-creation matrix on the root scope (no inherited tags). Per-stat name_tags are
// honored. tagged_name, when name_tags are present, supplies the flat name verbatim; when
// name_tags are empty, tagged_name is ignored and `name` is used.
TEST_F(ThreadLocalStoreExplicitTagsTest, TagStatCreationMatrixOnPlainScope) {
  // No name_tags, no tagged_name.
  Counter& c1 = scope_.counterFromTaggedName(makeStatName("rq"), std::nullopt, StatName());
  EXPECT_EQ("rq", c1.name());
  EXPECT_EQ("rq", c1.tagExtractedName());
  EXPECT_EQ(0, c1.tags().size());

  // With name_tags, no tagged_name -> tag values appended to canonical name.
  StatNameTagVector tags{{makeStatName("k"), makeStatName("v")}};
  Counter& c2 =
      scope_.counterFromTaggedName(makeStatName("active"), StatNameTagSpan(tags), StatName());
  EXPECT_EQ("active.k.v", c2.name());
  EXPECT_EQ("active", c2.tagExtractedName());
  ASSERT_EQ(1, c2.tags().size());
  EXPECT_EQ("k", c2.tags()[0].name_);
  EXPECT_EQ("v", c2.tags()[0].value_);

  // No name_tags, with tagged_name -> tagged_name is ignored when there are no tags.
  Counter& c3 =
      scope_.counterFromTaggedName(makeStatName("rx"), std::nullopt, makeStatName("rx.ignored"));
  EXPECT_EQ("rx", c3.name());
  EXPECT_EQ("rx", c3.tagExtractedName());
  EXPECT_EQ(0, c3.tags().size());

  // With name_tags + tagged_name -> caller-supplied tagged_name wins for the flat name; the
  // canonical name and tags still come from `name` / `name_tags`.
  Counter& c4 = scope_.counterFromTaggedName(makeStatName("cluster.tx"), StatNameTagSpan(tags),
                                             makeStatName("cluster.v.tx"));
  EXPECT_EQ("cluster.v.tx", c4.name());
  EXPECT_EQ("cluster.tx", c4.tagExtractedName());
  ASSERT_EQ(1, c4.tags().size());
}

// Explicit-tags scope-creation matrix. For each variation of (name_tags, tagged_name) creating a
// child scope, verify the child's prefix and the names/tag metadata of stats created in the child.
TEST_F(ThreadLocalStoreExplicitTagsTest, ExplicitTagsScopeCreationMatrix) {
  // No name_tags, no tagged_name -> child has flat == canonical == "a".
  ScopeSharedPtr s1 = scope_.scopeFromTaggedName(makeStatName("a"), StatNameTagSpan{}, StatName());
  EXPECT_EQ("a", symbol_table_.toString(s1->prefix()));
  Counter& s1c = s1->counterFromStatName(makeStatName("c"));
  EXPECT_EQ("a.c", s1c.name());
  EXPECT_EQ("a.c", s1c.tagExtractedName());
  EXPECT_EQ(0, s1c.tags().size());

  // No name_tags, with tagged_name -> tagged_name is ignored; child prefix == "b".
  ScopeSharedPtr s2 =
      scope_.scopeFromTaggedName(makeStatName("b"), StatNameTagSpan{}, makeStatName("b.ignored"));
  EXPECT_EQ("b", symbol_table_.toString(s2->prefix()));
  EXPECT_EQ("b.c", s2->counterFromStatName(makeStatName("c")).name());

  // With name_tags, no tagged_name -> child prefix is derived: "d.k.v".
  StatNameTagVector tags{{makeStatName("k"), makeStatName("v")}};
  ScopeSharedPtr s3 =
      scope_.scopeFromTaggedName(makeStatName("d"), StatNameTagSpan(tags), StatName());
  EXPECT_EQ("d.k.v", symbol_table_.toString(s3->prefix()));
  Counter& s3c = s3->counterFromStatName(makeStatName("c"));
  EXPECT_EQ("d.k.v.c", s3c.name());
  EXPECT_EQ("d.c", s3c.tagExtractedName());
  ASSERT_EQ(1, s3c.tags().size());
  EXPECT_EQ("k", s3c.tags()[0].name_);

  // With name_tags + tagged_name -> child uses caller-supplied tagged_name; tags propagate.
  ScopeSharedPtr s4 = scope_.scopeFromTaggedName(makeStatName("e"), StatNameTagSpan(tags),
                                                 makeStatName("e.custom"));
  EXPECT_EQ("e.custom", symbol_table_.toString(s4->prefix()));
  Counter& s4c = s4->counterFromStatName(makeStatName("c"));
  EXPECT_EQ("e.custom.c", s4c.name());
  EXPECT_EQ("e.c", s4c.tagExtractedName());
  ASSERT_EQ(1, s4c.tags().size());
  EXPECT_EQ("k", s4c.tags()[0].name_);
  EXPECT_EQ("v", s4c.tags()[0].value_);
}

// Explicit-tags stat-creation matrix on a scope that already carries inherited tags. The inherited
// scope tag must show up in every child stat regardless of whether the stat itself supplies tags
// or a tagged_name.
TEST_F(ThreadLocalStoreExplicitTagsTest, TagStatCreationMatrixOnTaggedScope) {
  StatNameTagVector prefix_tags{{makeStatName("cluster_name"), makeStatName("foo")}};
  ScopeSharedPtr cluster = scope_.scopeFromTaggedName(
      makeStatName("cluster"), StatNameTagSpan(prefix_tags), makeStatName("cluster.foo"));

  // No name_tags, no tagged_name. Inherited tag still propagates; flat name reuses tagged prefix.
  Counter& c1 = cluster->counterFromTaggedName(makeStatName("rq"), std::nullopt, StatName());
  EXPECT_EQ("cluster.foo.rq", c1.name());
  EXPECT_EQ("cluster.rq", c1.tagExtractedName());
  ASSERT_EQ(1, c1.tags().size());
  EXPECT_EQ("cluster_name", c1.tags()[0].name_);

  // No name_tags, with tagged_name. tagged_name is ignored when there are no own tags; inherited
  // tag still propagates.
  Counter& c2 =
      cluster->counterFromTaggedName(makeStatName("rx"), std::nullopt, makeStatName("rx.ignored"));
  EXPECT_EQ("cluster.foo.rx", c2.name());
  EXPECT_EQ("cluster.rx", c2.tagExtractedName());
  ASSERT_EQ(1, c2.tags().size());

  // With own name_tags, no tagged_name. Own tag is appended to flat name; both tags propagate as
  // metadata. The inherited scope tag is NOT duplicated in the flat name.
  StatNameTagVector own{{makeStatName("method"), makeStatName("get")}};
  Counter& c3 =
      cluster->counterFromTaggedName(makeStatName("calls"), StatNameTagSpan(own), StatName());
  EXPECT_EQ("cluster.foo.calls.method.get", c3.name());
  EXPECT_EQ("cluster.calls", c3.tagExtractedName());
  ASSERT_EQ(2, c3.tags().size());

  // With own name_tags + tagged_name. tagged_name wins for the flat name; canonical and tags
  // (inherited + own) are still derived from `name` / `name_tags`.
  Counter& c4 = cluster->counterFromTaggedName(makeStatName("tx"), StatNameTagSpan(own),
                                               makeStatName("tx.with.method.get"));
  EXPECT_EQ("cluster.foo.tx.with.method.get", c4.name());
  EXPECT_EQ("cluster.tx", c4.tagExtractedName());
  ASSERT_EQ(2, c4.tags().size());
}

TEST_F(StatsThreadLocalStoreTest, DeferredHistogramDeleteChunkedAndShutdown) {
  ScopedDeferStatDeletion defer_stat_deletion;
  // A real main dispatcher, run only by this thread, schedules the deletions. The mock TLS runs
  // cache cleanups inline, so the test can observe them.
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main");
  store_->initializeThreading(*main_dispatcher, tls_);

  constexpr size_t ChunkSize = DeferredMetricDeleter::MaxStatsToFlushPerEvent;
  constexpr size_t TotalHistograms = ChunkSize * 2 + 250;
  {
    ScopeSharedPtr temp_scope = store_->createScope("temp.");
    for (size_t i = 0; i < TotalHistograms; ++i) {
      temp_scope->histogramFromString(absl::StrCat("h", i), Histogram::Unit::Unspecified);
    }
    EXPECT_EQ(TotalHistograms, store_->histograms().size());
  }

  // Releasing the scope posted its cache cleanup to the main thread. Stop the main dispatcher
  // right after that cleanup releases the histograms, before any of them is deleted.
  main_dispatcher->post([&]() { main_dispatcher->exit(); });
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Histograms are removed from `histogram_set_` immediately, but are not deleted yet.
  EXPECT_EQ(0, store_->histograms().size());

  // Re-creating a histogram with the same name while the old one is queued succeeds.
  Histogram& recreated = scope_.histogramFromString("temp.h0", Histogram::Unit::Unspecified);
  EXPECT_EQ(1, store_->histograms().size());
  EXPECT_EQ("temp.h0", recreated.name());

  // Before each chunk of histograms is deleted, its IDs are cleared from the TLS caches. Log each
  // cleanup and post a marker; a callback posted during an event-loop iteration runs later in that
  // same iteration, so alternating entries show one chunk per iteration. Stop after two chunks.
  std::vector<std::string> events;
  size_t tls_cleanups = 0;
  ON_CALL(tls_, runOnAllThreads(_)).WillByDefault([&](std::function<void()> cb) {
    events.push_back("cleanup");
    cb();
    main_dispatcher->post([&events]() { events.push_back("marker"); });
    if (++tls_cleanups == 2) {
      main_dispatcher->exit();
    }
  });
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_THAT(events, ElementsAre("cleanup", "marker", "cleanup", "marker"));

  // Shutdown deletes the remaining 250 histograms without another cleanup.
  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
  EXPECT_EQ(2, tls_cleanups);
}

// Regression test for `shutdownThreading()` racing with a worker releasing the final
// `ParentHistogramImpl` reference while `alloc_.shutdownThreading()` is deleting stats.
TEST_F(StatsThreadLocalStoreTest, ShutdownThreadingConcurrentHistogramRelease1) {
  class HookedCounter : public Counter {
  public:
    HookedCounter(Counter* inner, std::function<void()> on_destroy)
        : inner_(inner), on_destroy_(std::move(on_destroy)) {}
    ~HookedCounter() override {
      if (on_destroy_) {
        on_destroy_();
      }
    }
    std::string name() const override { return inner_->name(); }
    StatName statName() const override { return inner_->statName(); }
    TagVector tags() const override { return inner_->tags(); }
    std::string tagExtractedName() const override { return inner_->tagExtractedName(); }
    StatName tagExtractedStatName() const override { return inner_->tagExtractedStatName(); }
    void iterateTagStatNames(const TagStatNameIterFn& fn) const override {
      inner_->iterateTagStatNames(fn);
    }
    bool used() const override { return inner_->used(); }
    void markUnused() override { inner_->markUnused(); }
    bool hidden() const override { return inner_->hidden(); }
    bool noTagExtraction() const override { return inner_->noTagExtraction(); }
    void markAsNoTagExtraction() override { inner_->markAsNoTagExtraction(); }
    SymbolTable& symbolTable() override { return inner_->symbolTable(); }
    const SymbolTable& constSymbolTable() const override { return inner_->constSymbolTable(); }
    void incRefCount() override { inner_->incRefCount(); }
    bool decRefCount() override { return inner_->decRefCount(); }
    uint32_t use_count() const override { return inner_->use_count(); }
    void add(uint64_t amount) override { inner_->add(amount); }
    void inc() override { inner_->inc(); }
    uint64_t latch() override { return inner_->latch(); }
    void reset() override { inner_->reset(); }
    uint64_t value() const override { return inner_->value(); }

  private:
    std::unique_ptr<Counter> inner_;
    std::function<void()> on_destroy_;
  };

  class HookedAllocator : public Allocator {
  public:
    HookedAllocator(SymbolTable& symbol_table, std::function<void()>& on_destroy)
        : Allocator(symbol_table), on_destroy_(on_destroy) {}

  protected:
    Counter* makeCounterInternal(StatName name, StatName tag_extracted_name,
                                 StatNameTagSpan stat_name_tags) override {
      return new HookedCounter(
          Allocator::makeCounterInternal(name, tag_extracted_name, stat_name_tags), [this]() {
            if (on_destroy_) {
              on_destroy_();
            }
          });
    }

  private:
    std::function<void()>& on_destroy_;
  };

  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main");
  std::function<void()> on_counter_destroy;
  HookedAllocator hooked_alloc(symbol_table_, on_counter_destroy);
  NiceMock<ThreadLocal::MockInstance> local_tls;
  ThreadLocalStoreImpl local_store(hooked_alloc);
  ScopedDeferStatDeletion defer_stat_deletion;
  local_store.initializeThreading(*dispatcher, local_tls);

  // Create a counter and histogram in a temporary scope, keep a sole reference
  // to the histogram, and release the scope so the counter is queued for deferred
  // deletion while the histogram remains registered in `histogram_set_`.
  ParentHistogramSharedPtr sole_histogram;
  {
    ScopeSharedPtr temp_scope = local_store.createScope("race.");
    temp_scope->counterFromString("c");
    temp_scope->histogramFromString("h", Histogram::Unit::Unspecified);
    ASSERT_EQ(1, local_store.histograms().size());
    sole_histogram = local_store.histograms()[0];
  }
  // Run the scope cache cleanup posted to the main thread, so only `sole_histogram` keeps the
  // histogram alive and the counter enters the deferred-deletion queue of `hooked_alloc`. Stop
  // the main dispatcher right after that cleanup, before the counter can be deleted.
  dispatcher->post([&]() { dispatcher->exit(); });
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // During `hooked_alloc.shutdownThreading()`, when the queued counter is deleted,
  // release `sole_histogram` on a worker thread (simulating a worker still running
  // during `InstanceBase::terminate()`).
  bool worker_released = false;
  on_counter_destroy = [&]() {
    if (sole_histogram != nullptr) {
      Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
      Thread::ThreadPtr worker = thread_factory.createThread([&]() { sole_histogram.reset(); });
      worker->join();
      worker_released = true;
    }
  };

  local_tls.shutdownGlobalThreading();
  local_store.shutdownThreading();
  local_tls.shutdownThread();
  EXPECT_TRUE(worker_released);
}

// Runs `HistogramThreadTest` with deferred stat deletion. `ScopedDeferStatDeletion` is listed
// first, so it is constructed before `HistogramThreadTest` initializes threading.
class HistogramThreadDeferredDeletionTest : public ScopedDeferStatDeletion,
                                            public HistogramThreadTest {};

TEST_F(HistogramThreadDeferredDeletionTest, CrossThreadRawPtrSafety) {
  ScopeSharedPtr temp_scope = store_->createScope("deferred_mt.");
  runOnMainBlocking([&]() {
    Counter& c = temp_scope->counterFromString("c");
    c.add(77);
    Gauge& g = temp_scope->gaugeFromString("g", Gauge::ImportMode::Accumulate);
    g.set(88);
    TextReadout& t = temp_scope->textReadoutFromString("t");
    t.set("alive");
    Histogram& h = temp_scope->histogramFromString("h", Histogram::Unit::Unspecified);
    h.recordValue(99);
  });
  mergeHistograms();

  // Grab the sole shared pointers and release the scope so only the worker holds the stats.
  CounterSharedPtr c_ptr = TestUtility::findCounter(*store_, "deferred_mt.c");
  GaugeSharedPtr g_ptr = store_->gauges()[0];
  TextReadoutSharedPtr t_ptr = store_->textReadouts()[0];
  ParentHistogramSharedPtr h_ptr = store_->histograms()[0];
  temp_scope.reset();
  // Drain the scope cleanup across all worker threads so only the local shared pointers remain.
  mainDispatchBlock();
  tlsBlock();
  mainDispatchBlock();

  // On the main thread, capture raw pointers without holding `RefcountPtr` references, let a
  // worker drop the final references while the main thread has not yielded, and verify all raw
  // pointers remain valid and readable until the main thread yields back to the dispatcher.
  runOnMainBlocking([&]() {
    const Counter* raw_c = nullptr;
    const Gauge* raw_g = nullptr;
    const TextReadout* raw_t = nullptr;
    const ParentHistogram* raw_h = nullptr;
    store_->forEachCounter(nullptr, [&](Counter& stat) {
      if (stat.name() == "deferred_mt.c") {
        raw_c = &stat;
      }
    });
    store_->forEachGauge(nullptr, [&](Gauge& stat) {
      if (stat.name() == "deferred_mt.g") {
        raw_g = &stat;
      }
    });
    store_->forEachTextReadout(nullptr, [&](TextReadout& stat) {
      if (stat.name() == "deferred_mt.t") {
        raw_t = &stat;
      }
    });
    store_->forEachHistogram(nullptr, [&](ParentHistogram& stat) {
      if (stat.name() == "deferred_mt.h") {
        raw_h = &stat;
      }
    });
    ASSERT_NE(nullptr, raw_c);
    ASSERT_NE(nullptr, raw_g);
    ASSERT_NE(nullptr, raw_t);
    ASSERT_NE(nullptr, raw_h);

    {
      BlockingBarrier worker_released(1);
      thread_dispatchers_[0]->post([&]() {
        c_ptr.reset();
        g_ptr.reset();
        t_ptr.reset();
        h_ptr.reset();
        worker_released.decrementCount();
      });
    }

    // Removed from the store immediately, yet raw pointers stay valid until main yields.
    EXPECT_EQ(nullptr, TestUtility::findCounter(*store_, "deferred_mt.c"));
    EXPECT_EQ(77, raw_c->value());
    EXPECT_EQ(88, raw_g->value());
    EXPECT_EQ("alive", raw_t->value());
    EXPECT_TRUE(raw_h->used());
  });

  // The stats left the store when released; yielding back to the main dispatcher lets their
  // deferred deletion proceed.
  mainDispatchBlock();
  EXPECT_EQ(0, store_->counters().size());
  EXPECT_EQ(0, store_->gauges().size());
  EXPECT_EQ(0, store_->textReadouts().size());
  EXPECT_EQ(0, store_->histograms().size());
}

// Runs `StatsThreadLocalStoreTest` with deferred stat deletion enabled or disabled.
class StatsThreadLocalStoreDeferStatDeletionTest : public StatsThreadLocalStoreTest,
                                                   public testing::WithParamInterface<bool> {
protected:
  StatsThreadLocalStoreDeferStatDeletionTest() : defer_stat_deletion_(GetParam()) {}

  ScopedDeferStatDeletion defer_stat_deletion_;
};

INSTANTIATE_TEST_SUITE_P(DeferStatDeletion, StatsThreadLocalStoreDeferStatDeletionTest,
                         testing::Bool(), [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Enabled" : "Disabled";
                         });

// Many tests, including ones outside Envoy, pass the default `NiceMock<Event::MockDispatcher>` to
// `initializeThreading()`. It runs `post()` callbacks inline, returns timers that never fire, and
// returns nullptr from `createSchedulableCallback()`. Releasing more than
// `MaxStatsToFlushPerEvent` stats with it must not crash or request a schedulable callback. The
// released stats are deleted right away, or with deferred deletion, by `shutdownThreading()`.
TEST_P(StatsThreadLocalStoreDeferStatDeletionTest, MockDispatcher) {
  EXPECT_CALL(main_thread_dispatcher_, createSchedulableCallback_(_)).Times(0);
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  const uint64_t num_symbols_before = symbol_table_.numSymbols();
  for (size_t i = 0; i <= DeferredMetricDeleter::MaxStatsToFlushPerEvent; ++i) {
    ScopeSharedPtr scope = store_->createScope("churn.");
    scope->counterFromString(absl::StrCat("c", i));
    scope->histogramFromString(absl::StrCat("h", i), Histogram::Unit::Unspecified);
  }
  EXPECT_EQ(0, store_->counters().size());
  EXPECT_EQ(0, store_->histograms().size());

  if (GetParam()) {
    // The released stats are still queued, so their names still hold symbols.
    EXPECT_GT(symbol_table_.numSymbols(), num_symbols_before);
  } else {
    EXPECT_EQ(num_symbols_before, symbol_table_.numSymbols());
  }

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
  EXPECT_EQ(num_symbols_before, symbol_table_.numSymbols());
}

// `initializeThreading()` captures `envoy.restart_features.defer_stat_deletion` only at startup, so
// changing the flag afterwards has no effect.
TEST_P(StatsThreadLocalStoreDeferStatDeletionTest, CapturedAtStartup) {
  store_->initializeThreading(main_thread_dispatcher_, tls_);
  ScopedDeferStatDeletion flipped(!GetParam());
  EXPECT_EQ(GetParam(), alloc_.deferredDeleteActive());
  EXPECT_EQ(GetParam(), store_->deferredDeleteActive());

  const uint64_t num_symbols_before = symbol_table_.numSymbols();
  {
    ScopeSharedPtr scope = store_->createScope("flipped.");
    scope->counterFromString("c");
    scope->histogramFromString("h", Histogram::Unit::Unspecified);
  }
  if (GetParam()) {
    // The released stats are queued, so their names still hold symbols.
    EXPECT_GT(symbol_table_.numSymbols(), num_symbols_before);
  } else {
    EXPECT_EQ(num_symbols_before, symbol_table_.numSymbols());
  }

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
  EXPECT_EQ(num_symbols_before, symbol_table_.numSymbols());
}

// Regression test for shutdownThreading() setting shutting_down_ before
// marking/clearing histogram_set_: if central_cache_entries_to_cleanup_.clear()
// drops the last reference to a ParentHistogramImpl, decHistogramRefCount()
// observes shutting_down_ == true, skips erasing from histogram_set_, and frees
// the histogram before the subsequent histogram_set_ loop calls setShuttingDown().
TEST_F(StatsThreadLocalStoreTest, ShutdownThreadingPendingScopeHistogramRelease) {
  std::vector<Event::PostCb> posted_callbacks;
  ON_CALL(main_thread_dispatcher_, post(_)).WillByDefault([&](Event::PostCb cb) {
    posted_callbacks.push_back(std::move(cb));
  });

  // Create a histogram in a temporary scope before initializeThreading() so its
  // sole reference is held by the scope's CentralCacheEntry (not in TLS cache).
  ScopeSharedPtr temp_scope = store_->createScope("pending_shutdown.");
  temp_scope->histogramFromString("h", Histogram::Unit::Unspecified);
  ASSERT_EQ(1, store_->histograms().size());

  store_->initializeThreading(main_thread_dispatcher_, tls_);

  // Dropping temp_scope queues its CentralCacheEntry in
  // central_cache_entries_to_cleanup_ and posts clearScopesFromCaches(), which
  // has not run yet when shutdownThreading() executes.
  temp_scope.reset();
  ASSERT_EQ(1, posted_callbacks.size());

  tls_.shutdownGlobalThreading();
  store_->shutdownThreading();
  tls_.shutdownThread();
}

// Regression test verifying that a worker releasing the final reference to a
// ParentHistogramImpl while shutdownThreading() is paused just before acquiring
// hist_mutex_ cannot observe shutting_down_ == true and free the histogram
// without removing it from histogram_set_.
TEST_F(StatsThreadLocalStoreTest, ShutdownThreadingConcurrentHistogramRelease2) {
  ON_CALL(main_thread_dispatcher_, post(_)).WillByDefault([](Event::PostCb) {});

  ParentHistogramSharedPtr sole_histogram;
  {
    ScopeSharedPtr temp_scope = store_->createScope("concurrent_shutdown.");
    temp_scope->histogramFromString("h", Histogram::Unit::Unspecified);
    ASSERT_EQ(1, store_->histograms().size());
    sole_histogram = store_->histograms()[0];
  }
  ASSERT_EQ(1, sole_histogram.use_count());

  store_->initializeThreading(main_thread_dispatcher_, tls_);
  tls_.shutdownGlobalThreading();

  store_->sync().enable();
  store_->sync().waitOn(ThreadLocalStoreImpl::ShutdownThreadingSync);

  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  Thread::ThreadPtr worker = thread_factory.createThread([&]() {
    store_->sync().barrierOn(ThreadLocalStoreImpl::ShutdownThreadingSync);
    sole_histogram.reset();
    store_->sync().signal(ThreadLocalStoreImpl::ShutdownThreadingSync);
  });

  store_->shutdownThreading();
  worker->join();
  tls_.shutdownThread();
}

} // namespace Stats
} // namespace Envoy
