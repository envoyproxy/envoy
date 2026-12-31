#pragma once

#include <algorithm>
#include <cstring>
#include <functional>
#include <string>

#include "envoy/stats/stats.h"
#include "envoy/stats/stats_matcher.h"
#include "envoy/stats/store.h"

#include "source/common/common/utility.h"
#include "source/common/stats/allocator.h"
#include "source/common/stats/histogram_impl.h"
#include "source/common/stats/null_counter.h"
#include "source/common/stats/null_gauge.h"
#include "source/common/stats/null_text_readout.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/tag_utility.h"
#include "source/common/stats/utility.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Stats {

// Isolated implementation of Stats::Store. This class is not thread-safe by
// itself, but a thread-safe wrapper can be built, e.g. TestIsolatedStoreImpl
// in test/integration/server.h.
class IsolatedStoreImpl : public Store {
public:
  IsolatedStoreImpl();
  explicit IsolatedStoreImpl(SymbolTable& symbol_table);
  ~IsolatedStoreImpl() override;

  // Lists the stats of the store. An isolated store owns its stats for its entire lifetime, so
  // the store must outlive the returned vectors.
  std::vector<CounterSharedPtr> counters() const { return counters_.toVector(); }
  std::vector<GaugeSharedPtr> gauges() const {
    // TODO(jmarantz): should we filter out gauges where
    // gauge.importMode() != Gauge::ImportMode::Uninitialized ?
    // I don't think this matters because that should only occur for gauges
    // received in a hot-restart transfer, and isolated-store gauges should
    // never be transmitted that way.
    return gauges_.toVector();
  }
  std::vector<ParentHistogramSharedPtr> histograms() const {
    return std::vector<ParentHistogramSharedPtr>{};
  }
  std::vector<TextReadoutSharedPtr> textReadouts() const { return text_readouts_.toVector(); }

  NullTextReadoutImpl& nullTextReadout() { return null_text_readout_; }

  // Stats::Store
  const SymbolTable& constSymbolTable() const override { return alloc_.constSymbolTable(); }
  SymbolTable& symbolTable() override { return alloc_.symbolTable(); }

  void deliverHistogramToSinks(const Histogram&, uint64_t) override {}
  ScopeSharedPtr rootScope() override;
  ConstScopeSharedPtr constRootScope() const override;

  void forEachCounter(SizeFn f_size, StatFn<Counter> f_stat) const override {
    counters_.forEachStat(f_size, f_stat);
  }

  void forEachGauge(SizeFn f_size, StatFn<Gauge> f_stat) const override {
    gauges_.forEachStat(f_size, f_stat);
  }

  void forEachTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const override {
    text_readouts_.forEachStat(f_size, f_stat);
  }

  void forEachHistogram(SizeFn f_size, StatFn<ParentHistogram> f_stat) const override {
    UNREFERENCED_PARAMETER(f_size);
    UNREFERENCED_PARAMETER(f_stat);
  }

  void forEachScope(SizeFn f_size, StatFn<const Scope> f_stat) const override {
    if (f_size != nullptr) {
      f_size(scopes_.size() + 1);
    }
    f_stat(*constRootScope());
    for (const ScopeSharedPtr& scope : scopes_) {
      f_stat(*scope);
    }
  }

  // An isolated store holds a reference to each of its stats for its entire lifetime, so a snapshot
  // never holds the last one, and there are no releases to defer.
  SnapshotReleaseRegistrySharedPtr snapshotReleaseRegistry() const override { return nullptr; }

  void evictUnused() override {
    // Do nothing. Eviction is only supported on the thread local stores.
  }

  void forEachSinkedCounter(SizeFn f_size, StatFn<Counter> f_stat) const override {
    forEachCounter(f_size, f_stat);
  }

  void forEachSinkedGauge(SizeFn f_size, StatFn<Gauge> f_stat) const override {
    forEachGauge(f_size, f_stat);
  }

  void forEachSinkedTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const override {
    forEachTextReadout(f_size, f_stat);
  }

  void forEachSinkedHistogram(SizeFn f_size, StatFn<ParentHistogram> f_stat) const override {
    UNREFERENCED_PARAMETER(f_size);
    UNREFERENCED_PARAMETER(f_stat);
  }

  NullCounterImpl& nullCounter() override { return null_counter_; }
  NullGaugeImpl& nullGauge() override { return null_gauge_; }

  bool iterate(const IterateFn<Counter>& fn) const override {
    return constRootScope()->iterate(fn);
  }
  bool iterate(const IterateFn<Gauge>& fn) const override { return constRootScope()->iterate(fn); }
  bool iterate(const IterateFn<Histogram>& fn) const override {
    return constRootScope()->iterate(fn);
  }
  bool iterate(const IterateFn<TextReadout>& fn) const override {
    return constRootScope()->iterate(fn);
  }

  void extractAndAppendTags(StatName, StatNamePool&, StatNameTagVector&) override {}
  void extractAndAppendTags(absl::string_view, StatNamePool&, StatNameTagVector&) override {}
  const TagVector& fixedTags() const override { CONSTRUCT_ON_FIRST_USE(TagVector); }

protected:
  /**
   * Provides a hook for sub-classes to define how to create new scopes. When
   * subclassing IsolatedStoreImpl you likely want to also subclass
   * IsolatedScopeImpl. Overriding this method enables scopes of the appropriate
   * type to be created from Store::rootScope(), Scope::scopeFromStatName, and
   * Scope::createScope, without needing to override those. makeScope is usually
   * implemented by "return std::make_shared<YourScopeType>(name, *this)".
   *
   * @param name the fully qualified stat name -- no further prefixing needed.
   */
  virtual ScopeSharedPtr makeScope(StatName name, StatsMatcherSharedPtr matcher = nullptr);

private:
  /**
   * A stats cache template that is used by the isolated store.
   */
  template <class Base> class IsolatedStatsCache {
  public:
    using CounterAllocator =
        std::function<RefcountPtr<Base>(const TagUtility::TagStatNameJoiner& joiner)>;
    using GaugeAllocator = std::function<RefcountPtr<Base>(
        const TagUtility::TagStatNameJoiner& joiner, Gauge::ImportMode)>;
    using HistogramAllocator = std::function<RefcountPtr<Base>(
        const TagUtility::TagStatNameJoiner& joiner, Histogram::Unit)>;
    using TextReadoutAllocator = std::function<RefcountPtr<Base>(
        const TagUtility::TagStatNameJoiner& joiner, TextReadout::Type)>;
    using BaseOptConstRef = OptRef<const Base>;

    IsolatedStatsCache(CounterAllocator alloc) : counter_alloc_(alloc) {}
    IsolatedStatsCache(GaugeAllocator alloc) : gauge_alloc_(alloc) {}
    IsolatedStatsCache(HistogramAllocator alloc) : histogram_alloc_(alloc) {}
    IsolatedStatsCache(TextReadoutAllocator alloc) : text_readout_alloc_(alloc) {}

    OptRef<Base> get(const TagUtility::TagStatNameJoiner& joiner,
                     OptRef<const StatsMatcher> matcher = {}) {
      StatName name = joiner.nameWithTags();

      // If we have a matcher and it rejects this stat, we return nullopt.
      if (matcher.has_value() && matcher->rejects(name)) {
        return {};
      }

      auto stat = stats_.find(name);
      if (stat != stats_.end()) {
        return *stat->second;
      }

      RefcountPtr<Base> new_stat = counter_alloc_(joiner);
      stats_.emplace(new_stat->statName(), new_stat);
      return *new_stat;
    }

    OptRef<Base> get(const TagUtility::TagStatNameJoiner& joiner, Gauge::ImportMode import_mode,
                     OptRef<const StatsMatcher> matcher = {}) {
      StatName name = joiner.nameWithTags();

      // If we have a matcher and it rejects this stat, we return nullopt.
      if (matcher.has_value() && import_mode != Gauge::ImportMode::HiddenAccumulate &&
          matcher->rejects(name)) {
        return {};
      }

      auto stat = stats_.find(name);
      if (stat != stats_.end()) {
        return *stat->second;
      }

      RefcountPtr<Base> new_stat = gauge_alloc_(joiner, import_mode);
      stats_.emplace(new_stat->statName(), new_stat);
      return *new_stat;
    }

    OptRef<Base> get(const TagUtility::TagStatNameJoiner& joiner, Histogram::Unit unit,
                     OptRef<const StatsMatcher> matcher = {}) {
      StatName name = joiner.nameWithTags();

      // If we have a matcher and it rejects this stat, we return nullopt.
      if (matcher.has_value() && matcher->rejects(name)) {
        return {};
      }

      auto stat = stats_.find(name);
      if (stat != stats_.end()) {
        return *stat->second;
      }

      RefcountPtr<Base> new_stat = histogram_alloc_(joiner, unit);
      stats_.emplace(new_stat->statName(), new_stat);
      return *new_stat;
    }

    OptRef<Base> get(const TagUtility::TagStatNameJoiner& joiner, TextReadout::Type type,
                     OptRef<const StatsMatcher> matcher = {}) {
      StatName name = joiner.nameWithTags();

      // If we have a matcher and it rejects this stat, we return nullopt.
      if (matcher.has_value() && matcher->rejects(name)) {
        return {};
      }

      auto stat = stats_.find(name);
      if (stat != stats_.end()) {
        return *stat->second;
      }

      RefcountPtr<Base> new_stat = text_readout_alloc_(joiner, type);
      stats_.emplace(new_stat->statName(), new_stat);
      return *new_stat;
    }

    std::vector<RefcountPtr<Base>> toVector() const {
      std::vector<RefcountPtr<Base>> vec;
      vec.reserve(stats_.size());
      for (auto& stat : stats_) {
        vec.push_back(stat.second);
      }

      return vec;
    }

    bool iterate(const IterateFn<Base>& fn) const {
      for (auto& stat : stats_) {
        if (!fn(*stat.second)) {
          return false;
        }
      }
      return true;
    }

    void forEachStat(SizeFn f_size, StatFn<Base> f_stat) const {
      if (f_size != nullptr) {
        f_size(stats_.size());
      }
      for (auto const& stat : stats_) {
        f_stat(*stat.second);
      }
    }

    BaseOptConstRef find(StatName name) const {
      auto stat = stats_.find(name);
      if (stat == stats_.end()) {
        return std::nullopt;
      }
      return makeOptRefFromPtr(stat->second.get());
    }

  private:
    StatNameHashMap<RefcountPtr<Base>> stats_;
    CounterAllocator counter_alloc_;
    GaugeAllocator gauge_alloc_;
    HistogramAllocator histogram_alloc_;
    TextReadoutAllocator text_readout_alloc_;
  };

  friend class IsolatedScopeImpl;

  IsolatedStoreImpl(std::unique_ptr<SymbolTable>&& symbol_table);

  SymbolTablePtr symbol_table_storage_;
  Allocator alloc_;
  IsolatedStatsCache<Counter> counters_;
  IsolatedStatsCache<Gauge> gauges_;
  IsolatedStatsCache<Histogram> histograms_;
  IsolatedStatsCache<TextReadout> text_readouts_;
  NullCounterImpl null_counter_;
  NullGaugeImpl null_gauge_;
  NullHistogramImpl null_histogram_;
  NullTextReadoutImpl null_text_readout_;

  // We construct the default-scope lazily to allow subclasses to override
  // makeScope(), making it easier to share infrastructure across subclasses
  // around managing scopes. Since you can't call an overridden virtual method
  // from a parent-class constructor, we instantiate this lazily after the
  // object has been fully constructed.
  //
  // This technically does not need to be declared mutable, but is conceptually
  // mutable because we can update this in the const method constRootScope().
  mutable ScopeSharedPtr lazy_default_scope_;

  std::vector<ScopeSharedPtr> scopes_;
};

class IsolatedScopeImpl : public Scope {
public:
  IsolatedScopeImpl(absl::string_view prefix, IsolatedStoreImpl& store,
                    StatsMatcherSharedPtr matcher = nullptr)
      : prefix_(prefix, store.symbolTable()), store_(store), scope_matcher_(std::move(matcher)) {}

  IsolatedScopeImpl(StatName prefix, IsolatedStoreImpl& store,
                    StatsMatcherSharedPtr matcher = nullptr)
      : prefix_(prefix, store.symbolTable()), store_(store), scope_matcher_(std::move(matcher)) {}

  ~IsolatedScopeImpl() override {
    if (cleanup_callback_) {
      cleanup_callback_();
    }
    prefix_.free(store_.symbolTable());
  }

  // Stats::Scope
  void setCleanupCallback(std::function<void()> callback) override {
    cleanup_callback_ = std::move(callback);
  }
  SymbolTable& symbolTable() override { return store_.symbolTable(); }
  const SymbolTable& constSymbolTable() const override { return store_.symbolTable(); }
  bool evictable() const override { return false; }
  Counter& counterFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                                 StatName tagged_name) override {
    const OptRef<const StatsMatcher> matcher = makeOptRefFromPtr(scope_matcher_.get());
    const TagUtility::TagStatNameJoiner joiner(prefix_.statName(), {}, prefix_.statName(),
                                               base_name, name_tags.value_or(StatNameTagSpan{}),
                                               tagged_name, symbolTable());
    return store_.counters_.get(joiner, matcher).value_or(store_.null_counter_);
  }
  Counter& counterFromMergedStatName(StatName tagged_name, StatName base_name,
                                     std::optional<StatNameTagSpan> tags) override;
  Gauge& gaugeFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                             StatName tagged_name, Gauge::ImportMode import_mode) override {
    const OptRef<const StatsMatcher> matcher = makeOptRefFromPtr(scope_matcher_.get());
    const TagUtility::TagStatNameJoiner joiner(prefix_.statName(), {}, prefix_.statName(),
                                               base_name, name_tags.value_or(StatNameTagSpan{}),
                                               tagged_name, symbolTable());
    auto gauge = store_.gauges_.get(joiner, import_mode, matcher);
    if (!gauge.has_value()) {
      return store_.null_gauge_;
    }
    gauge->mergeImportMode(import_mode);
    return *gauge;
  }
  Gauge& gaugeFromMergedStatName(StatName tagged_name, StatName base_name,
                                 std::optional<StatNameTagSpan> tags,
                                 Gauge::ImportMode import_mode) override;
  Histogram& histogramFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                                     StatName tagged_name, Histogram::Unit unit) override {
    const OptRef<const StatsMatcher> matcher = makeOptRefFromPtr(scope_matcher_.get());
    const TagUtility::TagStatNameJoiner joiner(prefix_.statName(), {}, prefix_.statName(),
                                               base_name, name_tags.value_or(StatNameTagSpan{}),
                                               tagged_name, symbolTable());
    return store_.histograms_.get(joiner, unit, matcher).value_or(store_.null_histogram_);
  }
  TextReadout& textReadoutFromTaggedName(StatName base_name,
                                         std::optional<StatNameTagSpan> name_tags,
                                         StatName tagged_name) override {
    const OptRef<const StatsMatcher> matcher = makeOptRefFromPtr(scope_matcher_.get());
    const TagUtility::TagStatNameJoiner joiner(prefix_.statName(), {}, prefix_.statName(),
                                               base_name, name_tags.value_or(StatNameTagSpan{}),
                                               tagged_name, symbolTable());
    return store_.text_readouts_.get(joiner, TextReadout::Type::Default, matcher)
        .value_or(store_.null_text_readout_);
  }

  ScopeSharedPtr createScopeWithTaggedName(absl::string_view base_name, TagStringViewSpan name_tags,
                                           absl::string_view tagged_name, bool evictable,
                                           const ScopeStatsLimitSettings& limits,
                                           StatsMatcherSharedPtr matcher) override;
  ScopeSharedPtr scopeFromTaggedName(StatName base_name, StatNameTagSpan name_tags,
                                     StatName tagged_name, bool evictable,
                                     const ScopeStatsLimitSettings& limits,
                                     StatsMatcherSharedPtr matcher) override;

  CounterOptConstRef findCounter(StatName name) const override {
    return store_.counters_.find(name);
  }
  GaugeOptConstRef findGauge(StatName name) const override { return store_.gauges_.find(name); }
  HistogramOptConstRef findHistogram(StatName name) const override {
    return store_.histograms_.find(name);
  }
  TextReadoutOptConstRef findTextReadout(StatName name) const override {
    return store_.text_readouts_.find(name);
  }

  bool iterate(const IterateFn<Counter>& fn) const override {
    return store_.counters_.iterate(iterFilter(fn));
  }
  bool iterate(const IterateFn<Gauge>& fn) const override {
    return store_.gauges_.iterate(iterFilter(fn));
  }
  bool iterate(const IterateFn<Histogram>& fn) const override {
    return store_.histograms_.iterate(iterFilter(fn));
  }
  bool iterate(const IterateFn<TextReadout>& fn) const override {
    return store_.text_readouts_.iterate(iterFilter(fn));
  }

  Counter& counterFromString(const std::string& name) override {
    StatNameManagedStorage storage(name, symbolTable());
    return counterFromStatName(storage.statName());
  }
  Gauge& gaugeFromString(const std::string& name, Gauge::ImportMode import_mode) override {
    StatNameManagedStorage storage(name, symbolTable());
    return gaugeFromStatName(storage.statName(), import_mode);
  }
  Histogram& histogramFromString(const std::string& name, Histogram::Unit unit) override {
    StatNameManagedStorage storage(name, symbolTable());
    return histogramFromStatName(storage.statName(), unit);
  }
  TextReadout& textReadoutFromString(const std::string& name) override {
    StatNameManagedStorage storage(name, symbolTable());
    return textReadoutFromStatName(storage.statName());
  }

  StatName prefix() const override { return prefix_.statName(); }
  IsolatedStoreImpl& store() override { return store_; }
  const IsolatedStoreImpl& constStore() const override { return store_; }

protected:
  void addScopeToStore(const ScopeSharedPtr& scope) { store_.scopes_.push_back(scope); }

  template <class StatType> IterateFn<StatType> iterFilter(const IterateFn<StatType>& fn) const {
    // We determine here what's in the scope by looking at name
    // prefixes. Strictly speaking this is not correct, as the same stat can be
    // in different scopes, e.g. counter "b.c" in scope "a", and counter "c"
    // created in scope "a.b".
    //
    // There is currently no mechanism to resurrect actual membership of a stat
    // in a scope, so we go by name matching. Note that this hack is not needed
    // in `ThreadLocalStore`, which has accurate maps describing which stats are
    // in which scopes.
    //
    // TODO(jmarantz): In the scope of this limited implementation, it would be
    // faster to match on the StatName prefix. This would be possible if
    // SymbolTable exposed a split() method.
    std::string prefix_str = constSymbolTable().toString(prefix_.statName());
    if (!prefix_str.empty() && !absl::EndsWith(prefix_str, ".")) {
      prefix_str += ".";
    }
    return [fn, prefix_str](StatType& stat) -> bool {
      return !absl::StartsWith(stat.name(), prefix_str) || fn(stat);
    };
  }

  StatNameStorage prefix_;
  IsolatedStoreImpl& store_;
  StatsMatcherSharedPtr scope_matcher_;
  std::function<void()> cleanup_callback_;
};

} // namespace Stats
} // namespace Envoy
