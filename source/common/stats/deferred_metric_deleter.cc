#include "source/common/stats/deferred_metric_deleter.h"

#include "source/common/common/assert.h"
#include "source/common/common/lock_guard.h"

namespace Envoy {
namespace Stats {

const char DeferredMetricDeleter::PostDrainSyncPoint[] = "post-drain";

DeferredMetricDeleter::DeferredMetricDeleter(std::function<void()> before_chunk_cb)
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
  deleted_since_yield_ = 0;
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
    if (queue_.empty() || queue_.back().size() >= MaxDeletesPerChunk) {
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
    postDrain(post_dispatcher.ref(), std::move(alive));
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
  std::vector<Metric*> batch;
  {
    Thread::LockGuard lock(mutex_);
    if (!active()) {
      return;
    }
    if (!queue_.empty()) {
      batch = std::move(queue_.front());
      queue_.pop_front();
    }
  }
  if (!batch.empty() && before_chunk_cb_) {
    before_chunk_cb_();
  }
  for (Metric* metric : batch) {
    delete metric;
  }
  deleted_since_yield_ += batch.size();
  OptRef<Event::Dispatcher> next_iteration_dispatcher;
  {
    Thread::LockGuard lock(mutex_);
    if (!active()) {
      return;
    }
    if (!queue_.empty() || deleted_since_yield_ >= MaxDeletesPerChunk) {
      // Keep `drain_posted_` true while yielding to the next event-loop
      // iteration so workers do not post same-iteration callbacks even when
      // repeated small refills temporarily empty `queue_`.
      next_iteration_dispatcher = main_thread_dispatcher_;
    } else {
      drain_posted_ = false;
    }
  }
  if (next_iteration_dispatcher.has_value()) {
    if (next_drain_cb_ == nullptr) {
      next_drain_cb_ = next_iteration_dispatcher->createSchedulableCallback([this]() {
        deleted_since_yield_ = 0;
        drain();
      });
    }
    // Schedule for the next event-loop iteration so main-thread I/O and timers
    // can run between deletion chunks.
    next_drain_cb_->scheduleCallbackNextIteration();
  }
}

} // namespace Stats
} // namespace Envoy
