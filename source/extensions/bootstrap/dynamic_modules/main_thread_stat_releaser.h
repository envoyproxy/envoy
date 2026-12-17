#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/stats/stats.h"

#include "source/common/common/lock_guard.h"
#include "source/common/common/thread.h"
#include "source/common/common/thread_annotations.h"

#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace DynamicModules {

/**
 * Releases on the main thread the stat references of the stats iterations that a module runs on
 * other threads. Such a reference may be the last one to a stat whose scope was removed during the
 * iteration, and stats are released on the main thread. Until the main thread runs, this holds a
 * single reference per stat, so a module that keeps iterating while the main thread is busy does
 * not accumulate a snapshot of the store per iteration.
 *
 * Must be owned by a `std::shared_ptr`, which the release posted to the main thread shares.
 */
class MainThreadStatReleaser : public std::enable_shared_from_this<MainThreadStatReleaser> {
public:
  explicit MainThreadStatReleaser(Event::Dispatcher& main_thread_dispatcher)
      : main_thread_dispatcher_(main_thread_dispatcher) {}

  /**
   * Takes over the references in `stats`, a snapshot of counters or gauges, and releases them on
   * the main thread. May be called on any thread.
   */
  template <class StatType> void release(std::vector<Stats::RefcountPtr<StatType>>&& stats) {
    {
      Thread::LockGuard lock(mutex_);
      StatRefSet<StatType>& pending = pendingLockHeld<StatType>();
      for (Stats::RefcountPtr<StatType>& stat : stats) {
        // Moves the snapshot's reference into `pending`. If the stat is already pending, absl
        // leaves `stat` holding its reference, which stats.clear() below releases; if insert()
        // moved from `stat` anyway, the element it moved into would release it instead. Either way
        // that is one decrement, and not the last one, since `pending` holds the stat.
        pending.insert(std::move(stat));
      }
      // The main thread cannot release `pending` while the lock is held.
      stats.clear();
      if (release_posted_ || pending.empty()) {
        return;
      }
      release_posted_ = true;
    }
    main_thread_dispatcher_.post([self = shared_from_this()]() { self->releasePending(); });
  }

private:
  // Hashes a stat reference by the stat it points to, which is also how `RefcountPtr` compares.
  struct StatRefHash {
    template <class StatType> size_t operator()(const Stats::RefcountPtr<StatType>& stat) const {
      return absl::Hash<const StatType*>()(stat.get());
    }
  };
  template <class StatType>
  using StatRefSet = absl::flat_hash_set<Stats::RefcountPtr<StatType>, StatRefHash>;

  template <class StatType>
  StatRefSet<StatType>& pendingLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    if constexpr (std::is_same_v<StatType, Stats::Counter>) {
      return counters_;
    } else {
      return gauges_;
    }
  }

  void releasePending() {
    StatRefSet<Stats::Counter> counters;
    StatRefSet<Stats::Gauge> gauges;
    {
      Thread::LockGuard lock(mutex_);
      counters.swap(counters_);
      gauges.swap(gauges_);
      release_posted_ = false;
    }
    // Destroying `counters` and `gauges` here, on the main thread, releases their references.
  }

  Event::Dispatcher& main_thread_dispatcher_;
  Thread::MutexBasicLockable mutex_;
  // One reference to each stat waiting for the main thread.
  StatRefSet<Stats::Counter> counters_ ABSL_GUARDED_BY(mutex_);
  StatRefSet<Stats::Gauge> gauges_ ABSL_GUARDED_BY(mutex_);
  // Whether a release is posted to the main thread and has not started yet.
  bool release_posted_ ABSL_GUARDED_BY(mutex_){false};
};

} // namespace DynamicModules
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
