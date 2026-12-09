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
 * `Metric` pointers in FIFO chunks of up to `FlushChunkSize` and schedule
 * draining on the main thread. Each main-thread event-loop iteration deletes
 * whole chunks for as long as the next chunk fits within
 * `MaxStatsToFlushPerEvent`, counting drains posted for metrics released after
 * an earlier drain in the same iteration, and leaves the rest for later
 * iterations, so large stat churn does not starve main-thread I/O or timers.
 *
 * Before `initialize()` or after `shutdown()`, `enqueue()` returns `false` so
 * the caller deletes the `Metric` synchronously.
 */
class DeferredMetricDeleter {
public:
  static const char PostDrainSyncPoint[];
  // Upper bound on metrics deleted per main-thread event-loop iteration.
  static constexpr size_t MaxStatsToFlushPerEvent = 1000;
  // Metrics are queued, and deleted, in whole chunks of at most this many.
  static constexpr size_t FlushChunkSize = 250;
  static_assert(FlushChunkSize <= MaxStatsToFlushPerEvent);
  using BeforeChunkCb = std::function<void(const std::vector<Metric*>& chunk)>;

  /**
   * @param before_chunk_cb optional callback invoked on the main thread with
   *     each chunk right before its metrics are deleted (with the internal
   *     mutex released).
   */
  explicit DeferredMetricDeleter(BeforeChunkCb before_chunk_cb = nullptr);
  ~DeferredMetricDeleter();

  /**
   * Enables deferred main-thread deletion on `main_thread_dispatcher`. The
   * dispatcher must outlive every `enqueue()` call that may still be in
   * progress when `shutdown()` returns; in production, that means until worker
   * threads have been joined.
   */
  void initialize(Event::Dispatcher& main_thread_dispatcher);

  /**
   * Disables deferred deletion, cancels any scheduled continuation callback,
   * and synchronously deletes all currently queued metrics. Must be called on
   * the main thread. Other threads may still call `enqueue()`; once deferred
   * deletion is disabled, it returns `false` and they delete their metrics
   * synchronously.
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
  void drainInline();
  void deleteChunk(const std::vector<Metric*>& chunk);

  const BeforeChunkCb before_chunk_cb_;
  mutable Thread::MutexBasicLockable mutex_;
  OptRef<Event::Dispatcher> main_thread_dispatcher_ ABSL_GUARDED_BY(mutex_);
  std::atomic<bool> active_{false};
  bool drain_posted_ ABSL_GUARDED_BY(mutex_){false};
  std::shared_ptr<std::atomic<bool>> drain_alive_ ABSL_GUARDED_BY(mutex_);
  // FIFO queue of deletion chunks (each capped at `FlushChunkSize`), deleted
  // within a per-iteration budget to avoid starving main-thread I/O and timers.
  absl::chunked_queue<std::vector<Metric*>> queue_ ABSL_GUARDED_BY(mutex_);
  // Main-thread only.
  Event::SchedulableCallbackPtr next_drain_cb_;
  // Metrics deleted by event-loop drains since `next_drain_cb_` last ran, at
  // most `MaxStatsToFlushPerEvent`. Main-thread only.
  size_t flushed_since_yield_{0};
  Thread::ThreadSynchronizer sync_;
};

} // namespace Stats
} // namespace Envoy
