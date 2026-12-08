#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"
#include "envoy/stats/stats.h"

#include "source/common/common/thread.h"
#include "source/common/common/thread_annotations.h"
#include "source/common/common/thread_synchronizer.h"

#include "absl/container/chunked_queue.h"

namespace Envoy {
namespace Stats {

/**
 * Manages deferred, chunked deletion of `Metric` objects on the main thread.
 *
 * Once initialized with the main-thread dispatcher, calls to `enqueue()` buffer
 * `Metric` pointers in FIFO chunks of up to `MaxDeletesPerChunk` and schedule
 * draining on the main thread, yielding to the next event-loop iteration once a
 * chunk remains or `MaxDeletesPerChunk` deletions have run since the previous
 * yield, so sustained stat churn does not starve main-thread I/O or timers.
 *
 * Before `initialize()` or after `shutdown()`, `enqueue()` returns `false` so
 * the caller deletes the `Metric` synchronously.
 */
class DeferredMetricDeleter {
public:
  static const char PostDrainSyncPoint[];
  static constexpr size_t MaxDeletesPerChunk = 1000;

  /**
   * @param before_chunk_cb optional callback invoked on the main thread after
   *     popping a non-empty chunk and before deleting its metrics (with the
   *     internal mutex released).
   */
  explicit DeferredMetricDeleter(std::function<void()> before_chunk_cb = nullptr);
  ~DeferredMetricDeleter();

  /**
   * Enables deferred main-thread deletion on `main_thread_dispatcher`.
   */
  void initialize(Event::Dispatcher& main_thread_dispatcher);

  /**
   * Disables deferred deletion, cancels any scheduled continuation callback,
   * and synchronously deletes all currently queued metrics.
   */
  void shutdown();

  /**
   * @return `true` while deferred deletion is active (between `initialize()` and `shutdown()`).
   */
  bool active() const { return active_.load(std::memory_order_acquire); }

  /**
   * @return `true` if no metrics are currently queued for deletion.
   */
  bool empty() const;

  /**
   * Enqueues `metric` for main-thread deletion if deferred deletion is active.
   *
   * @param metric the `Metric` to delete on the main thread. Ownership transfers
   *     to this deleter only when this method returns `true`.
   * @return `true` if `metric` was queued for deferred deletion, or `false` if
   *     deferred deletion is inactive (caller must delete `metric` itself).
   */
  bool enqueue(Metric* metric);

  /**
   * @return a thread synchronizer used for testing shutdown and `post()` interleavings.
   */
  Thread::ThreadSynchronizer& sync() { return sync_; }

private:
  void postDrain(Event::Dispatcher& dispatcher, std::shared_ptr<std::atomic<bool>> alive);
  void drain();

  const std::function<void()> before_chunk_cb_;
  mutable Thread::MutexBasicLockable mutex_;
  OptRef<Event::Dispatcher> main_thread_dispatcher_ ABSL_GUARDED_BY(mutex_);
  std::atomic<bool> active_{false};
  bool drain_posted_ ABSL_GUARDED_BY(mutex_){false};
  std::shared_ptr<std::atomic<bool>> drain_alive_ ABSL_GUARDED_BY(mutex_);
  // FIFO queue of deletion chunks (each capped at `MaxDeletesPerChunk`), drained
  // on the main thread while yielding between iterations to avoid starving I/O and timers.
  absl::chunked_queue<std::vector<Metric*>> queue_ ABSL_GUARDED_BY(mutex_);
  // Main-thread only.
  Event::SchedulableCallbackPtr next_drain_cb_;
  size_t deleted_since_yield_{0};
  Thread::ThreadSynchronizer sync_;
};

} // namespace Stats
} // namespace Envoy
