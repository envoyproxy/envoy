#include "source/common/stats/deferred_metric_deleter.h"

#include <chrono>

#include "source/common/common/assert.h"
#include "source/common/common/lock_guard.h"

namespace Envoy {
namespace Stats {

const char DeferredMetricDeleter::BeforePostSyncPoint[] = "before-post";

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
  flush_pending_ = false;
  alive_ = std::make_shared<std::atomic<bool>>(true);
}

void DeferredMetricDeleter::shutdown() {
  absl::chunked_queue<std::vector<Metric*>> to_delete;
  {
    Thread::LockGuard lock(mutex_);
    active_.store(false, std::memory_order_release);
    main_thread_dispatcher_.reset();
    flush_pending_ = false;
    if (alive_ != nullptr) {
      alive_->store(false, std::memory_order_release);
      alive_.reset();
    }
    to_delete.swap(queue_);
  }
  flush_timer_.reset();
  for (const std::vector<Metric*>& chunk : to_delete) {
    for (Metric* metric : chunk) {
      delete metric;
    }
  }
}

bool DeferredMetricDeleter::empty() const {
  Thread::LockGuard lock(mutex_);
  return queue_.empty();
}

bool DeferredMetricDeleter::enqueue(Metric* metric) {
  // While inactive, e.g. for the whole process when deferred stat deletion is disabled at startup,
  // return without taking `mutex_`, so a release costs one atomic load.
  if (!active()) {
    return false;
  }
  OptRef<Event::Dispatcher> dispatcher;
  std::shared_ptr<std::atomic<bool>> alive;
  {
    Thread::LockGuard lock(mutex_);
    if (!active() || !main_thread_dispatcher_.has_value()) {
      return false;
    }
    if (queue_.empty() || queue_.back().size() >= MaxStatsToFlushPerEvent) {
      queue_.emplace_back();
    }
    queue_.back().push_back(metric);
    if (!flush_pending_) {
      flush_pending_ = true;
      dispatcher = main_thread_dispatcher_;
      alive = alive_;
    }
  }
  if (dispatcher.has_value()) {
    // Timers can only be armed on their dispatcher's thread, so post there to arm it.
    sync_.syncPoint(BeforePostSyncPoint);
    dispatcher->post(
        [this, &main_thread_dispatcher = dispatcher.ref(), alive = std::move(alive)]() {
          if (alive->load(std::memory_order_acquire)) {
            armFlushTimer(main_thread_dispatcher);
          }
        });
  }
  return true;
}

void DeferredMetricDeleter::armFlushTimer(Event::Dispatcher& dispatcher) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (flush_timer_ == nullptr) {
    flush_timer_ = dispatcher.createTimer([this]() { flush(); });
  }
  flush_timer_->enableTimer(std::chrono::milliseconds(0));
}

void DeferredMetricDeleter::flush() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  std::vector<Metric*> chunk;
  {
    Thread::LockGuard lock(mutex_);
    if (!active()) {
      return;
    }
    if (queue_.empty()) {
      flush_pending_ = false;
      return;
    }
    chunk = std::move(queue_.front());
    queue_.pop_front();
  }
  if (before_chunk_cb_) {
    before_chunk_cb_(chunk);
  }
  for (Metric* metric : chunk) {
    delete metric;
  }
  {
    Thread::LockGuard lock(mutex_);
    if (!active()) {
      return;
    }
    if (queue_.empty()) {
      flush_pending_ = false;
      return;
    }
  }
  // More chunks remain. A zero-delay timer re-armed from its own callback fires
  // on a later event-loop iteration, after main-thread I/O and other timers.
  flush_timer_->enableTimer(std::chrono::milliseconds(0));
}

} // namespace Stats
} // namespace Envoy
