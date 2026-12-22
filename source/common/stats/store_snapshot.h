#pragma once

#include <cstddef>
#include <functional>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/refcount_ptr.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats.h"
#include "envoy/stats/store.h"

namespace Envoy {
namespace Stats {

/**
 * Lists the stats of one type in a store and holds a reference to each, so that code can read them
 * with no stats lock held: a module's bootstrap iteration, or a main-thread reader that continues
 * across callbacks, as the admin Prometheus handler does across response chunks. The references
 * keep the stats alive even if their scopes are deleted or the stats are evicted in the meantime.
 * Callers see only references to the stats, so they cannot extend the stats' lifetime past the
 * snapshot's. Like any holder of stat references, destroy the snapshot on the main thread, or
 * release it with releaseOnMainThread().
 *
 * Instantiated for `Counter`, `Gauge`, `ParentHistogram`, and `TextReadout`.
 */
template <class StatType> class StatSnapshot {
public:
  using StatRefs = std::vector<std::reference_wrapper<const StatType>>;

  /**
   * Constructs an empty snapshot.
   */
  StatSnapshot() = default;

  /**
   * @param store the store whose stats to list.
   */
  explicit StatSnapshot(const Store& store);

  // Movable but not copyable.
  StatSnapshot(StatSnapshot&&) noexcept = default;
  StatSnapshot& operator=(StatSnapshot&&) noexcept = default;
  StatSnapshot(const StatSnapshot&) = delete;
  StatSnapshot& operator=(const StatSnapshot&) = delete;

  /**
   * @return the stats in the snapshot.
   */
  const StatRefs& stats() const { return refs_; }

  /**
   * Releases the snapshot off the main thread, leaving it empty. Each reference that is not the
   * last one to its stat is dropped right here, without taking a lock. The others may be the last
   * references to stats whose scopes were removed, or that were evicted, while they were held.
   * Stats are released on the main thread, so those references are posted together to
   * `main_thread_dispatcher`.
   *
   * The main thread thus does work only for stats that are being destroyed, rather than for every
   * reference. A stat waits in at most one such post at a time: while it waits, the post holds a
   * reference, so no other holder's reference to it is the last one. However often snapshots are
   * released, the pending posts hold at most one reference to each stat.
   *
   * @param main_thread_dispatcher the dispatcher of the main thread.
   * @return the number of references posted to the main thread.
   */
  size_t releaseOnMainThread(Event::Dispatcher& main_thread_dispatcher);

private:
  std::vector<RefcountPtr<StatType>> holds_;
  StatRefs refs_;
};

/**
 * Lists the stats of a store, holding a `StatSnapshot` of each type, for main-thread readers.
 */
class StoreSnapshot {
public:
  // The same type as `StatSnapshot<StatType>::StatRefs`, in a form that deduces `StatType`.
  template <class StatType> using StatRefs = std::vector<std::reference_wrapper<const StatType>>;

  /**
   * @param store the store whose stats to list.
   * @param include_text_readouts whether to list the store's text readouts too.
   */
  StoreSnapshot(const Store& store, bool include_text_readouts);
  StoreSnapshot(const StoreSnapshot&) = delete;
  StoreSnapshot& operator=(const StoreSnapshot&) = delete;

  const StatRefs<Counter>& counters() const { return counters_.stats(); }
  const StatRefs<Gauge>& gauges() const { return gauges_.stats(); }
  const StatRefs<ParentHistogram>& histograms() const { return histograms_.stats(); }
  const StatRefs<TextReadout>& textReadouts() const { return text_readouts_.stats(); }

private:
  StatSnapshot<Counter> counters_;
  StatSnapshot<Gauge> gauges_;
  StatSnapshot<ParentHistogram> histograms_;
  StatSnapshot<TextReadout> text_readouts_;
};

/**
 * Holds a reference to stats selected from scopes, so that main-thread code can read them across
 * main-thread callbacks, as admin `/stats` does with the stats of the scopes it has expanded
 * between response chunks. The references keep the stats alive even if they are evicted in the
 * meantime. Callers keep only references or pointers to the stats, which are valid until the
 * snapshot is cleared or destroyed. Like any holder of stat references, clear or destroy the
 * snapshot on the main thread.
 *
 * The references are released together, when the snapshot is cleared or destroyed, rather than as
 * callers finish with each stat. So the memory of a held stat that is evicted, or whose scope is
 * removed, is reclaimed only then. Until then, the stat also remains in its store, so looking up
 * its name again, as when code recreates an evicted stat, finds the held stat with its value rather
 * than a new one.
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
