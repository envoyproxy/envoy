#pragma once

#include <cstddef>
#include <functional>
#include <iterator>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/refcount_ptr.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats.h"
#include "envoy/stats/store.h"

#include "source/common/common/assert.h"

namespace Envoy {
namespace Stats {

/**
 * A read-only view of stats held in a vector of `RefcountPtr`s, such as the stats of a
 * `StatSnapshot`, presenting each stat as `const StatType&`. The view holds no references of its
 * own, so the vector must outlive it, and it exposes no owning pointers, so callers cannot extend
 * the lifetime of the stats. Like `absl::Span`, it converts implicitly from the vector it views.
 */
template <class StatType> class RangeView {
public:
  class Iterator {
  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = StatType;
    using difference_type = std::ptrdiff_t;
    using pointer = const StatType*;
    using reference = const StatType&;

    Iterator() = default;

    reference operator*() const { return **stat_; }
    pointer operator->() const { return stat_->get(); }
    Iterator& operator++() {
      ++stat_;
      return *this;
    }
    Iterator operator++(int) {
      Iterator prev = *this;
      ++stat_;
      return prev;
    }
    bool operator==(const Iterator& other) const { return stat_ == other.stat_; }
    bool operator!=(const Iterator& other) const { return stat_ != other.stat_; }

  private:
    friend class RangeView;
    explicit Iterator(const RefcountPtr<StatType>* stat) : stat_(stat) {}

    const RefcountPtr<StatType>* stat_{nullptr};
  };

  /**
   * Constructs an empty view.
   */
  RangeView() = default;

  /**
   * @param stats the stats to view, which must outlive the view.
   */
  RangeView(const std::vector<RefcountPtr<StatType>>& stats)
      : stats_(stats.data()), size_(stats.size()) {}

  Iterator begin() const { return Iterator(stats_); }
  Iterator end() const { return Iterator(stats_ + size_); }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  const StatType& operator[](size_t index) const {
    ASSERT(index < size_);
    return *stats_[index];
  }
  const StatType& front() const { return (*this)[0]; }

private:
  const RefcountPtr<StatType>* stats_{nullptr};
  size_t size_{0};
};

/**
 * Lists the stats of one type in a store and holds a reference to each, so that code can read them
 * with no stats lock held: a module's bootstrap iteration, or a main-thread reader that continues
 * across callbacks, as the admin Prometheus handler does across response chunks. The references
 * keep the stats alive even if their scopes are deleted or the stats are evicted in the meantime.
 * Callers see only references to the stats, so they cannot extend the stats' lifetime past the
 * snapshot's. Like any holder of stat references, destroy the snapshot on the main thread, or
 * release it with releaseOnMainThread().
 *
 * The snapshot keeps one `RefcountPtr` per stat, and `stats()` views them in place.
 *
 * Instantiated for `Counter`, `Gauge`, `ParentHistogram`, and `TextReadout`.
 */
template <class StatType> class StatSnapshot {
public:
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
   * @return the stats in the snapshot, valid until the snapshot is released or destroyed.
   */
  RangeView<StatType> stats() const { return holds_; }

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
};

/**
 * Lists the stats of a store, holding a `StatSnapshot` of each type, for main-thread readers.
 */
class StoreSnapshot {
public:
  /**
   * @param store the store whose stats to list.
   * @param include_text_readouts whether to list the store's text readouts too.
   */
  StoreSnapshot(const Store& store, bool include_text_readouts);
  StoreSnapshot(const StoreSnapshot&) = delete;
  StoreSnapshot& operator=(const StoreSnapshot&) = delete;

  RangeView<Counter> counters() const { return counters_.stats(); }
  RangeView<Gauge> gauges() const { return gauges_.stats(); }
  RangeView<ParentHistogram> histograms() const { return histograms_.stats(); }
  RangeView<TextReadout> textReadouts() const { return text_readouts_.stats(); }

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
