#pragma once

#include <cstddef>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/stats/refcount_ptr.h"

namespace Envoy {
namespace Stats {

/**
 * Releases `stats`, stat references held off the main thread, such as a snapshot that a dynamic
 * module iterated on another thread. Each reference that is not the last one to its stat is dropped
 * right here, without taking a lock. The others may be the last references to stats whose scopes
 * were removed, or that were evicted, while they were held. Stats are released on the main thread,
 * so those references are posted together to `main_thread_dispatcher`.
 *
 * The main thread thus does work only for stats that are being destroyed, rather than for every
 * reference. A stat waits in at most one such post at a time: while it waits, the post holds a
 * reference, so no other holder's reference to it is the last one.
 *
 * @param stats the references to release.
 * @param main_thread_dispatcher the dispatcher of the main thread.
 * @return the number of references posted to the main thread.
 */
template <class StatType>
size_t releaseOnMainThreadIfLast(std::vector<RefcountPtr<StatType>>&& stats,
                                 Event::Dispatcher& main_thread_dispatcher) {
  std::vector<RefcountPtr<StatType>> maybe_last;
  for (RefcountPtr<StatType>& stat : stats) {
    if (!stat.resetIfNotLast()) {
      maybe_last.push_back(std::move(stat));
    }
  }
  stats.clear();
  const size_t num_posted = maybe_last.size();
  if (num_posted > 0) {
    main_thread_dispatcher.post(
        [maybe_last = std::move(maybe_last)]() mutable { maybe_last.clear(); });
  }
  return num_posted;
}

} // namespace Stats
} // namespace Envoy
