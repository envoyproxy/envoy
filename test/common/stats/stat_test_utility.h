#pragma once

#include <functional>
#include <memory>

#include "envoy/stats/store.h"

#include "source/common/stats/allocator.h"
#include "source/common/stats/isolated_store_impl.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/test_common/global.h"

#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Stats {

// Helper methods to facilitate using testing::ElementsAre with bucket vectors.
bool operator==(const ParentHistogram::Bucket& a, const ParentHistogram::Bucket& b);
std::ostream& operator<<(std::ostream& out, const ParentHistogram::Bucket& bucket);

namespace TestUtil {

// TODO(#34847): This alias is deprecated. Remove this, and the #include, and the build dep.
using MemoryTest = Memory::TestUtil::MemoryTest;

class TestSymbolTableHelper {
public:
  SymbolTable& symbolTable() { return symbol_table_; }
  const SymbolTable& constSymbolTable() const { return symbol_table_; }

private:
  SymbolTableImpl symbol_table_;
};

// Symbol table wrapper that instantiates a shared, reference-counted, global
// symbol table. This is needed by the mocking infrastructure, as Envoy mocks
// are constructed without any context, but StatNames that are symbolized from
// one mock may need to be entered into stat storage in another one. Thus they
// must be connected by global state.
class TestSymbolTable {
public:
  SymbolTable& operator*() { return global_.get().symbolTable(); }
  const SymbolTable& operator*() const { return global_.get().constSymbolTable(); }
  SymbolTable* operator->() { return &global_.get().symbolTable(); }
  const SymbolTable* operator->() const { return &global_.get().constSymbolTable(); }
  Envoy::Test::Global<TestSymbolTableHelper> global_;
};

/**
 * Calls fn for a sampling of plausible stat names given a number of clusters.
 * This is intended for memory and performance benchmarking, where the syntax of
 * the names may be material to the measurements. Here we are deliberately not
 * claiming this is a complete stat set, which will change over time. Instead we
 * are aiming for consistency over time in order to create unit tests against
 * fixed memory budgets.
 *
 * @param num_clusters the number of clusters for which to generate stats.
 * @param fn the function to call with every stat name.
 */
void forEachSampleStat(int num_clusters, bool include_other_stats,
                       std::function<void(absl::string_view)> fn);

class SymbolTableProvider {
public:
  TestSymbolTable global_symbol_table_;
};

// Helper class to use in lieu of an actual Stats::Store for doing lookups by
// name. The intent is to remove the deprecated Scope::counter(const
// std::string&) methods, and always use this class for accessing stats by
// name.
//
// This string-based lookup wrapper is needed because the underlying name
// representation, StatName, has multiple ways to represent the same string,
// depending on which name segments are symbolic (known at compile time), and
// which are dynamic (e.g. based on the request, e.g. request-headers, ssl
// cipher, grpc method, etc). While the production Store implementations
// use the StatName as a key, we must use strings in tests to avoid forcing
// the tests to construct the StatName using the same pattern of dynamic
// and symbol strings as production.
class TestStore : public SymbolTableProvider, public IsolatedStoreImpl {
public:
  TestStore();

  // Constructs a store using a symbol table, allowing for explicit sharing.
  explicit TestStore(SymbolTable& symbol_table);

  Counter& counter(const std::string& name) { return rootScope()->counterFromString(name); }
  Gauge& gauge(const std::string& name, Gauge::ImportMode import_mode) {
    return rootScope()->gaugeFromString(name, import_mode);
  }
  Histogram& histogram(const std::string& name, Histogram::Unit unit) {
    return rootScope()->histogramFromString(name, unit);
  }
  TextReadout& textReadout(const std::string& name) {
    return rootScope()->textReadoutFromString(name);
  }
  void deliverHistogramToSinks(const Histogram& histogram, uint64_t value) override {
    histogram_values_map_[histogram.name()].push_back(value);
  }

  // New APIs available for tests.
  CounterOptConstRef findCounterByString(const std::string& name) const;
  GaugeOptConstRef findGaugeByString(const std::string& name) const;
  HistogramOptConstRef findHistogramByString(const std::string& name) const;
  std::vector<uint64_t> histogramValues(const std::string& name, bool clear);
  // Returns whether the given histogram has recorded any value since it was
  // created.
  bool histogramRecordedValues(const std::string& name) const;

protected:
  ScopeSharedPtr makeScope(StatName name, StatsMatcherSharedPtr matcher = nullptr) override;

private:
  friend class TestScope;

  // The Store keeps a flat map of all the counters in all scopes.
  absl::flat_hash_map<std::string, Counter*> counter_map_;
  absl::flat_hash_map<std::string, Gauge*> gauge_map_;
  absl::flat_hash_map<std::string, Histogram*> histogram_map_;
  absl::flat_hash_map<std::string, std::vector<uint64_t>> histogram_values_map_;
};

class TestScope : public IsolatedScopeImpl {
public:
  TestScope(const std::string& prefix, TestStore& store);
  TestScope(StatName prefix, TestStore& store);
  TestScope(StatName prefix, TestStore& store, StatsMatcherSharedPtr matcher);

  // Override the Stats::Store methods for name-based lookup of stats, to use
  // and update the string-maps in this class. Note that IsolatedStoreImpl
  // does not support deletion of stats, so we only have to track additions
  // to keep the maps up-to-date.
  //
  // Stats::Scope
  Counter& counterFromString(const std::string& name) override;
  Gauge& gaugeFromString(const std::string& name, Gauge::ImportMode import_mode) override;
  Histogram& histogramFromString(const std::string& name, Histogram::Unit unit) override;
  Counter& counterFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                                 StatName tagged_name) override;
  Gauge& gaugeFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                             StatName tagged_name, Gauge::ImportMode import_mode) override;
  Histogram& histogramFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                                     StatName tagged_name, Histogram::Unit unit) override;
  TestStore& store() override { return store_; }
  const TestStore& constStore() const override { return store_; }

protected:
  std::string statNameWithTags(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                               StatName tagged_name);

private:
  static std::string addDot(const std::string& prefix) {
    if (prefix.empty() || prefix[prefix.size() - 1] == '.') {
      return prefix;
    }
    return prefix + ".";
  }

  void verifyConsistency(StatName ref_stat_name, StatName base_name,
                         std::optional<StatNameTagSpan> name_tags, StatName tagged_name);

  TestStore& store_;
  const std::string prefix_str_;
};

// Serializes a number into a uint8_t array, and check that it de-serializes to
// the same number. The serialized number is also returned, which can be
// checked in unit tests, but ignored in fuzz tests.
std::vector<uint8_t> serializeDeserializeNumber(uint64_t number);

// Serializes a string into a MemBlock and then decodes it.
void serializeDeserializeString(absl::string_view in);

class TestSinkPredicates : public SinkPredicates {
public:
  ~TestSinkPredicates() override = default;

  bool has(StatName name) { return sinked_stat_names_.contains(name); }

  // Note: The backing store for the StatName needs to live longer than the
  // TestSinkPredicates object.
  void add(StatName name) { sinked_stat_names_.insert(name); }

  // SinkPredicates
  bool includeCounter(const Counter& counter) override {
    return sinked_stat_names_.contains(counter.statName());
  }
  bool includeGauge(const Gauge& gauge) override {
    return sinked_stat_names_.contains(gauge.statName());
  }
  bool includeTextReadout(const TextReadout& text_readout) override {
    return sinked_stat_names_.contains(text_readout.statName());
  }
  bool includeHistogram(const Histogram& histogram) override {
    return sinked_stat_names_.contains(histogram.statName());
  }

private:
  StatNameHashSet sinked_stat_names_;
};

// A `Counter` that forwards every call to `inner`, which it owns, and runs `on_destroy` from its
// destructor, so tests can observe when, and on which thread, a counter is deleted.
class HookedCounter : public Counter {
public:
  HookedCounter(Counter* inner, std::function<void()> on_destroy)
      : inner_(inner), on_destroy_(std::move(on_destroy)) {}
  ~HookedCounter() override {
    if (on_destroy_) {
      on_destroy_();
    }
  }

  // Metric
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
  bool evictable() const override { return inner_->evictable(); }
  void markEvictable() override { inner_->markEvictable(); }
  SymbolTable& symbolTable() override { return inner_->symbolTable(); }
  const SymbolTable& constSymbolTable() const override { return inner_->constSymbolTable(); }

  // RefcountInterface
  void incRefCount() override { inner_->incRefCount(); }
  bool decRefCount() override { return inner_->decRefCount(); }
  uint32_t use_count() const override { return inner_->use_count(); }
  bool decRefCountIfNotLast() override { return inner_->decRefCountIfNotLast(); }

  // Counter
  void add(uint64_t amount) override { inner_->add(amount); }
  void inc() override { inner_->inc(); }
  uint64_t latch() override { return inner_->latch(); }
  void reset() override { inner_->reset(); }
  uint64_t value() const override { return inner_->value(); }

private:
  std::unique_ptr<Counter> inner_;
  const std::function<void()> on_destroy_;
};

// An `Allocator` that wraps each counter it creates in a `HookedCounter` running
// `on_counter_destroy`. Like `NotifyingAllocator` in test/integration/server.h, its stat sets
// then hold the wrappers, so tests can also check that deleting a released counter destroys the
// wrapper rather than the inner counter.
class HookedCounterAllocator : public Allocator {
public:
  HookedCounterAllocator(SymbolTable& symbol_table, std::function<void()> on_counter_destroy)
      : Allocator(symbol_table), on_counter_destroy_(std::move(on_counter_destroy)) {}

protected:
  Counter* makeCounterInternal(StatName name, StatName tag_extracted_name,
                               StatNameTagSpan stat_name_tags) override {
    return new HookedCounter(
        Allocator::makeCounterInternal(name, tag_extracted_name, stat_name_tags),
        on_counter_destroy_);
  }

private:
  const std::function<void()> on_counter_destroy_;
};

} // namespace TestUtil
} // namespace Stats
} // namespace Envoy
