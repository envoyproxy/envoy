#pragma once

#include <functional>
#include <vector>

#include "envoy/stats/histogram.h"
#include "envoy/stats/refcount_ptr.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats.h"
#include "envoy/stats/store.h"

namespace Envoy {
namespace Stats {

/**
 * Lists the stats of a store and holds a reference to each, so that main-thread code can read them
 * across main-thread callbacks, as the admin Prometheus handler does across response chunks. The
 * references keep the stats alive even if their scopes are deleted or the stats are evicted in the
 * meantime. Callers see only references to the stats, so they cannot extend the stats' lifetime
 * past the snapshot's. Like any holder of stat references, destroy the snapshot on the main thread.
 */
class StoreSnapshot {
public:
  template <class StatType> using StatRefs = std::vector<std::reference_wrapper<const StatType>>;

  /**
   * @param store the store whose stats to list.
   * @param include_text_readouts whether to list the store's text readouts too.
   */
  StoreSnapshot(const Store& store, bool include_text_readouts);
  StoreSnapshot(const StoreSnapshot&) = delete;
  StoreSnapshot& operator=(const StoreSnapshot&) = delete;

  const StatRefs<Counter>& counters() const { return counters_.refs_; }
  const StatRefs<Gauge>& gauges() const { return gauges_.refs_; }
  const StatRefs<ParentHistogram>& histograms() const { return histograms_.refs_; }
  const StatRefs<TextReadout>& textReadouts() const { return text_readouts_.refs_; }

private:
  template <class StatType> struct HeldStats {
    std::vector<RefcountPtr<StatType>> holds_;
    StatRefs<StatType> refs_;
  };

  template <class StatType> static void reserve(HeldStats<StatType>& held, size_t size);
  template <class StatType> static void hold(HeldStats<StatType>& held, StatType& stat);

  HeldStats<Counter> counters_;
  HeldStats<Gauge> gauges_;
  HeldStats<ParentHistogram> histograms_;
  HeldStats<TextReadout> text_readouts_;
};

/**
 * Holds a reference to stats selected from scopes, so that main-thread code can read them across
 * main-thread callbacks, as admin `/stats` does with the stats of the scopes it has expanded
 * between response chunks. The references keep the stats alive even if they are evicted in the
 * meantime. Callers keep only references or pointers to the stats, which are valid until the
 * snapshot is cleared or destroyed. Like any holder of stat references, clear or destroy the
 * snapshot on the main thread.
 */
class ScopeSnapshot {
public:
  template <class StatType> using AcceptFn = std::function<bool(StatType&)>;

  ScopeSnapshot() = default;
  ScopeSnapshot(const ScopeSnapshot&) = delete;
  ScopeSnapshot& operator=(const ScopeSnapshot&) = delete;

  /**
   * Visits each stat of `StatType` in `scope`, holding a reference to the ones `accept` returns
   * true for. `accept` runs while the scope keeps the stat alive, and must not create or delete
   * stats.
   */
  template <class StatType> void add(const Scope& scope, const AcceptFn<StatType>& accept) {
    scope.iterate(IterateFn<StatType>([this, &accept](StatType& stat) -> bool {
      if (accept(stat)) {
        held_.push_back(RefcountPtr<Metric>(&stat));
      }
      return true;
    }));
  }

  /**
   * Releases the references, after which stats that only the snapshot held may be freed.
   */
  void clear() { held_.clear(); }

private:
  std::vector<RefcountPtr<Metric>> held_;
};

} // namespace Stats
} // namespace Envoy
