#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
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
 * Once initialized with the main-thread dispatcher, `enqueue()` buffers
 * `Metric` pointers in FIFO chunks of up to `MaxStatsToFlushPerEvent`. The
 * first metric enqueued while no flush is pending posts to the main thread,
 * which arms a zero-delay timer. Each time the timer fires, it deletes the
 * oldest chunk and re-arms itself if more chunks remain. A timer fires at most
 * once per event-loop iteration, so at most `MaxStatsToFlushPerEvent` metrics
 * are deleted per iteration, and main-thread I/O and other timers run between
 * chunks.
 *
 * With a dispatcher whose timers never fire, such as the default
 * `NiceMock<Event::MockDispatcher>`, queued metrics are deleted by `shutdown()`.
 *
 * Before `initialize()` or after `shutdown()`, `enqueue()` returns `false` so
 * the caller deletes the `Metric` synchronously.
 */
class DeferredMetricDeleter {
public:
  static const char BeforePostSyncPoint[];
  // Upper bound on metrics deleted per main-thread event-loop iteration, and
  // the capacity of each queued chunk.
  static constexpr size_t MaxStatsToFlushPerEvent = 1000;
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
   * Disables deferred deletion, destroys the flush timer, and synchronously
   * deletes all currently queued metrics. Must be called on the main thread,
   * before the dispatcher passed to `initialize()` is destroyed. Other threads
   * may still call `enqueue()`; once deferred deletion is disabled, it returns
   * `false` and they delete their metrics synchronously.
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
  void armFlushTimer(Event::Dispatcher& dispatcher);
  void flush();

  const BeforeChunkCb before_chunk_cb_;
  mutable Thread::MutexBasicLockable mutex_;
  OptRef<Event::Dispatcher> main_thread_dispatcher_ ABSL_GUARDED_BY(mutex_);
  std::atomic<bool> active_{false};
  // True from the `enqueue()` that posts to arm `flush_timer_` until a flush
  // finds the queue empty. While true, `enqueue()` does not post.
  bool flush_pending_ ABSL_GUARDED_BY(mutex_){false};
  // Cleared by `shutdown()` so callbacks posted before it do nothing.
  std::shared_ptr<std::atomic<bool>> alive_ ABSL_GUARDED_BY(mutex_);
  // FIFO queue of chunks, each holding up to `MaxStatsToFlushPerEvent` metrics.
  absl::chunked_queue<std::vector<Metric*>> queue_ ABSL_GUARDED_BY(mutex_);
  // Zero-delay timer that deletes one chunk per firing. Main-thread only.
  Event::TimerPtr flush_timer_;
  Thread::ThreadSynchronizer sync_;
};

} // namespace Stats
} // namespace Envoy
