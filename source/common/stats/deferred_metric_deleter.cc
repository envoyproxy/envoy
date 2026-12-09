#include "source/common/stats/deferred_metric_deleter.h"

#include "source/common/common/assert.h"
#include "source/common/common/lock_guard.h"

namespace Envoy {
namespace Stats {

namespace {

// The deleter whose `enqueue()` is inside `Dispatcher::post()` on this thread.
// Production dispatchers only queue posted callbacks, so a drain that finds its
// own deleter here was run inline by a test dispatcher.
thread_local const DeferredMetricDeleter* posting_deleter = nullptr;

} // namespace

const char DeferredMetricDeleter::PostDrainSyncPoint[] = "post-drain";

DeferredMetricDeleter::DeferredMetricDeleter(BeforeChunkCb before_chunk_cb)
    : before_chunk_cb_(std::move(before_chunk_cb)) {}

DeferredMetricDeleter::~DeferredMetricDeleter() {
  shutdown();
  ASSERT(empty());
}

void DeferredMetricDeleter::initialize(Event::Dispatcher& main_thread_dispatcher) {
  Thread::LockGuard lock(mutex_);
  main_thread_dispatcher_ = main_thread_dispatcher;
  active_.store(true, std::memory_order_release);
  drain_posted_ = false;
  drain_alive_ = std::make_shared<std::atomic<bool>>(true);
}

void DeferredMetricDeleter::shutdown() {
  absl::chunked_queue<std::vector<Metric*>> to_delete;
  {
    Thread::LockGuard lock(mutex_);
    active_.store(false, std::memory_order_release);
    main_thread_dispatcher_.reset();
    drain_posted_ = false;
    if (drain_alive_ != nullptr) {
      drain_alive_->store(false, std::memory_order_release);
      drain_alive_.reset();
    }
    to_delete.swap(queue_);
  }
  next_drain_cb_.reset();
  flushed_since_yield_ = 0;
  for (const std::vector<Metric*>& batch : to_delete) {
    for (Metric* metric : batch) {
      delete metric;
    }
  }
}

bool DeferredMetricDeleter::empty() const {
  Thread::LockGuard lock(mutex_);
  return queue_.empty();
}

bool DeferredMetricDeleter::enqueue(Metric* metric) {
  OptRef<Event::Dispatcher> post_dispatcher;
  std::shared_ptr<std::atomic<bool>> alive;
  {
    Thread::LockGuard lock(mutex_);
    if (!active() || !main_thread_dispatcher_.has_value()) {
      return false;
    }
    if (queue_.empty() || queue_.back().size() >= FlushChunkSize) {
      queue_.emplace_back();
    }
    queue_.back().push_back(metric);
    if (!drain_posted_) {
      drain_posted_ = true;
      post_dispatcher = main_thread_dispatcher_;
      alive = drain_alive_;
    }
  }
  if (post_dispatcher.has_value()) {
    sync_.syncPoint(PostDrainSyncPoint);
    const DeferredMetricDeleter* const outer_posting_deleter = posting_deleter;
    posting_deleter = this;
    postDrain(post_dispatcher.ref(), std::move(alive));
    posting_deleter = outer_posting_deleter;
  }
  return true;
}

void DeferredMetricDeleter::postDrain(Event::Dispatcher& dispatcher,
                                      std::shared_ptr<std::atomic<bool>> alive) {
  dispatcher.post([this, alive = std::move(alive)]() {
    if (alive->load(std::memory_order_acquire)) {
      drain();
    }
  });
}

void DeferredMetricDeleter::drain() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (posting_deleter == this) {
    drainInline();
    return;
  }
  // Delete whole chunks while the next one fits in what is left of this
  // event-loop iteration's budget. Drains posted after an earlier drain in the
  // same iteration share that budget: only `next_drain_cb_`, which runs on a
  // later iteration, resets `flushed_since_yield_`. Without a continuation the
  // count carries over, which can only make the next yield come sooner.
  OptRef<Event::Dispatcher> next_iteration_dispatcher;
  while (true) {
    std::vector<Metric*> chunk;
    {
      Thread::LockGuard lock(mutex_);
      if (!active()) {
        return;
      }
      if (queue_.empty() ||
          flushed_since_yield_ + queue_.front().size() > MaxStatsToFlushPerEvent) {
        if (!queue_.empty() || flushed_since_yield_ >= MaxStatsToFlushPerEvent) {
          // Keep `drain_posted_` true so metrics released before the next
          // iteration do not post another drain into this one.
          next_iteration_dispatcher = main_thread_dispatcher_;
        } else {
          drain_posted_ = false;
        }
        break;
      }
      chunk = std::move(queue_.front());
      queue_.pop_front();
    }
    deleteChunk(chunk);
    flushed_since_yield_ += chunk.size();
  }
  if (next_iteration_dispatcher.has_value()) {
    if (next_drain_cb_ == nullptr) {
      next_drain_cb_ = next_iteration_dispatcher->createSchedulableCallback([this]() {
        flushed_since_yield_ = 0;
        drain();
      });
    }
    // Schedule for the next event-loop iteration so main-thread I/O and timers
    // can run between flushes.
    next_drain_cb_->scheduleCallbackNextIteration();
  }
}

void DeferredMetricDeleter::drainInline() {
  // The dispatcher ran this drain inside `enqueue()`. There is no event loop to
  // yield to, and such test dispatchers need not support schedulable callbacks,
  // so delete everything queued, including metrics enqueued while deleting.
  while (true) {
    std::vector<Metric*> chunk;
    {
      Thread::LockGuard lock(mutex_);
      if (!active()) {
        return;
      }
      if (queue_.empty()) {
        drain_posted_ = false;
        return;
      }
      chunk = std::move(queue_.front());
      queue_.pop_front();
    }
    deleteChunk(chunk);
  }
}

void DeferredMetricDeleter::deleteChunk(const std::vector<Metric*>& chunk) {
  if (before_chunk_cb_) {
    before_chunk_cb_(chunk);
  }
  for (Metric* metric : chunk) {
    delete metric;
  }
}

} // namespace Stats
} // namespace Envoy
