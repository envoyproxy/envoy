#include "source/common/stats/store_snapshot.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

#include "envoy/common/time.h"
#include "envoy/event/deferred_deletable.h"
#include "envoy/event/evwatch.h"
#include "envoy/event/schedulable_cb.h"

#include "source/common/common/thread_annotations.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Stats {

namespace {

// Calls the `Store::forEach*()` method for each stat type. `StatFn<StatType>` is constructed
// explicitly by the caller, so these overloads are not ambiguous.
void forEachStat(const Store& store, SizeFn size_fn, StatFn<Counter> stat_fn) {
  store.forEachCounter(std::move(size_fn), std::move(stat_fn));
}
void forEachStat(const Store& store, SizeFn size_fn, StatFn<Gauge> stat_fn) {
  store.forEachGauge(std::move(size_fn), std::move(stat_fn));
}
void forEachStat(const Store& store, SizeFn size_fn, StatFn<ParentHistogram> stat_fn) {
  store.forEachHistogram(std::move(size_fn), std::move(stat_fn));
}
void forEachStat(const Store& store, SizeFn size_fn, StatFn<TextReadout> stat_fn) {
  store.forEachTextReadout(std::move(size_fn), std::move(stat_fn));
}

class ReleaseQueue;

// Tracks active per-dispatcher release queues using weak pointers so concurrent snapshot releases
// targeting the same dispatcher coalesce into one queue and share a per-iteration chunk budget,
// while completed or destroyed dispatchers leave no strong references behind.
// Lock order everywhere: `ReleaseQueueRegistry::mutex_` before `ReleaseQueue::mutex_`.
struct ReleaseQueueRegistry {
  static ReleaseQueueRegistry& get() {
    static auto* instance = new ReleaseQueueRegistry();
    return *instance;
  }

  absl::Mutex mutex_;
  absl::flat_hash_map<Event::Dispatcher*, std::weak_ptr<ReleaseQueue>>
      queues_ ABSL_GUARDED_BY(mutex_);
};

// Per-dispatcher queue that drains pending stat references on the main thread, one chunk per
// event-loop iteration, via a `SchedulableCallback` scheduled for the next iteration so the event
// loop polls ready I/O and fires expired timers between chunks. Registers as an `Evwatch::Observer`
// while draining across iterations so dispatcher teardown mid-drain cancels the callback and
// releases any remaining stats before libevent teardown.
class ReleaseQueue : public Event::Evwatch::Observer,
                     public std::enable_shared_from_this<ReleaseQueue> {
public:
  static void enqueue(Event::Dispatcher& dispatcher, std::vector<RefcountPtr<Metric>>&& stats,
                      size_t chunk_size) {
    std::shared_ptr<ReleaseQueue> new_queue;
    {
      ReleaseQueueRegistry& registry = ReleaseQueueRegistry::get();
      absl::MutexLock reg_lock(registry.mutex_);
      auto it = registry.queues_.find(&dispatcher);
      if (it != registry.queues_.end()) {
        if (std::shared_ptr<ReleaseQueue> existing = it->second.lock()) {
          absl::MutexLock queue_lock(existing->mutex_);
          if (!existing->retired_ && !existing->closed_) {
            existing->pending_.reserve(existing->pending_.size() + stats.size());
            for (RefcountPtr<Metric>& stat : stats) {
              existing->pending_.push_back(std::move(stat));
            }
            existing->chunk_size_ = std::min(existing->chunk_size_, chunk_size);
            return;
          }
        }
      }
      new_queue =
          std::shared_ptr<ReleaseQueue>(new ReleaseQueue(dispatcher, std::move(stats), chunk_size));
      registry.queues_[&dispatcher] = new_queue;
    }
    dispatcher.post([queue = std::move(new_queue)]() { queue->onPost(); });
  }

  ~ReleaseQueue() override {
    ReleaseQueueRegistry& registry = ReleaseQueueRegistry::get();
    absl::MutexLock reg_lock(registry.mutex_);
    auto it = registry.queues_.find(&dispatcher_);
    if (it != registry.queues_.end() && it->second.expired()) {
      registry.queues_.erase(it);
    }
  }

  void onPrepare(MonotonicTime, std::optional<MonotonicTime::duration>) override {}
  void onCheck(MonotonicTime) override {}

  void onClose() override {
    std::vector<RefcountPtr<Metric>> to_clear;
    {
      ReleaseQueueRegistry& registry = ReleaseQueueRegistry::get();
      absl::MutexLock reg_lock(registry.mutex_);
      absl::MutexLock queue_lock(mutex_);
      closed_ = true;
      retired_ = true;
      to_clear.swap(pending_);
      auto it = registry.queues_.find(&dispatcher_);
      if (it != registry.queues_.end() && it->second.lock().get() == this) {
        registry.queues_.erase(it);
      }
    }
    auto keep_alive = std::move(observer_keep_alive_);
    cb_.reset();
    to_clear.clear();
  }

private:
  // Defers destruction of `cb_` and this queue until after `onNextIteration()` returns so `cb_` is
  // never destroyed while its callback frame is active.
  struct DeferredCleanup : public Event::DeferredDeletable {
    DeferredCleanup(std::shared_ptr<ReleaseQueue> queue, Event::SchedulableCallbackPtr cb)
        : queue_(std::move(queue)), cb_(std::move(cb)) {}
    std::shared_ptr<ReleaseQueue> queue_;
    Event::SchedulableCallbackPtr cb_;
  };

  ReleaseQueue(Event::Dispatcher& dispatcher, std::vector<RefcountPtr<Metric>>&& stats,
               size_t chunk_size)
      : dispatcher_(dispatcher), pending_(std::move(stats)), chunk_size_(chunk_size) {}

  void onPost() {
    auto keep_alive = shared_from_this();
    std::vector<RefcountPtr<Metric>> batch;
    {
      absl::MutexLock queue_lock(mutex_);
      if (closed_) {
        return;
      }
      takeChunkLockHeld(batch);
    }
    batch.clear();
    if (!retireIfEmpty()) {
      scheduleNextIteration();
    }
  }

  void onNextIteration() {
    auto keep_alive = shared_from_this();
    std::vector<RefcountPtr<Metric>> batch;
    {
      absl::MutexLock queue_lock(mutex_);
      if (closed_) {
        return;
      }
      takeChunkLockHeld(batch);
    }
    batch.clear();
    if (retireIfEmpty()) {
      if (observer_keep_alive_ != nullptr || cb_ != nullptr) {
        auto observer_ref = std::move(observer_keep_alive_);
        auto cb = std::move(cb_);
        dispatcher_.unregisterEvwatchObserver(*this);
        dispatcher_.deferredDelete(
            std::make_unique<DeferredCleanup>(std::move(observer_ref), std::move(cb)));
      }
      return;
    }
    cb_->scheduleCallbackNextIteration();
  }

  void scheduleNextIteration() {
    if (cb_ == nullptr) {
      cb_ = dispatcher_.createSchedulableCallback([this]() { onNextIteration(); });
      if (cb_ == nullptr) {
        drainAllOnMainThread();
        return;
      }
    }
    if (observer_keep_alive_ == nullptr) {
      observer_keep_alive_ = shared_from_this();
      dispatcher_.registerEvwatchObserver(*this);
    }
    cb_->scheduleCallbackNextIteration();
  }

  void drainAllOnMainThread() {
    while (true) {
      std::vector<RefcountPtr<Metric>> batch;
      {
        absl::MutexLock queue_lock(mutex_);
        if (closed_) {
          return;
        }
        batch.swap(pending_);
      }
      batch.clear();
      if (retireIfEmpty()) {
        return;
      }
    }
  }

  void takeChunkLockHeld(std::vector<RefcountPtr<Metric>>& batch)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    const size_t count = std::min(pending_.size(), chunk_size_);
    const size_t new_size = pending_.size() - count;
    batch.reserve(count);
    for (size_t i = new_size; i < pending_.size(); ++i) {
      batch.push_back(std::move(pending_[i]));
    }
    pending_.erase(pending_.begin() + new_size, pending_.end());
  }

  bool retireIfEmpty() {
    ReleaseQueueRegistry& registry = ReleaseQueueRegistry::get();
    absl::MutexLock reg_lock(registry.mutex_);
    absl::MutexLock queue_lock(mutex_);
    if (closed_) {
      return true;
    }
    if (!pending_.empty()) {
      return false;
    }
    retired_ = true;
    auto it = registry.queues_.find(&dispatcher_);
    if (it != registry.queues_.end() && it->second.lock().get() == this) {
      registry.queues_.erase(it);
    }
    return true;
  }

  Event::Dispatcher& dispatcher_;
  absl::Mutex mutex_;
  std::vector<RefcountPtr<Metric>> pending_ ABSL_GUARDED_BY(mutex_);
  size_t chunk_size_ ABSL_GUARDED_BY(mutex_);
  bool retired_ ABSL_GUARDED_BY(mutex_){false};
  bool closed_ ABSL_GUARDED_BY(mutex_){false};

  // Main-thread-only state.
  Event::SchedulableCallbackPtr cb_;
  std::shared_ptr<ReleaseQueue> observer_keep_alive_;
};

} // namespace

template <class StatType> StatSnapshot<StatType>::StatSnapshot(const Store& store) {
  // Each forEach*() holds the store's lock for its stat type while it runs, so every stat it visits
  // is alive, and the reference taken here keeps it alive after the lock is released. Only the
  // references are taken under the lock; callers read names and values afterwards.
  forEachStat(
      store, [this](size_t size) { holds_.reserve(size); },
      StatFn<StatType>([this](StatType& stat) { holds_.push_back(RefcountPtr<StatType>(&stat)); }));
}

template <class StatType>
size_t StatSnapshot<StatType>::releaseOnMainThread(Event::Dispatcher& main_thread_dispatcher,
                                                   size_t chunk_size) {
  ASSERT(chunk_size > 0);
  const size_t effective_chunk_size = std::max<size_t>(chunk_size, 1);
  std::vector<RefcountPtr<Metric>> maybe_last;
  for (RefcountPtr<StatType>& stat : holds_) {
    if (!stat.resetIfNotLast()) {
      maybe_last.push_back(std::move(stat));
    }
  }
  holds_.clear();
  const size_t num_posted = maybe_last.size();
  if (num_posted > 0) {
    ReleaseQueue::enqueue(main_thread_dispatcher, std::move(maybe_last), effective_chunk_size);
  }
  return num_posted;
}

template class StatSnapshot<Counter>;
template class StatSnapshot<Gauge>;
template class StatSnapshot<ParentHistogram>;
template class StatSnapshot<TextReadout>;

StoreSnapshot::StoreSnapshot(const Store& store, bool include_text_readouts)
    : counters_(store), gauges_(store), histograms_(store),
      text_readouts_(include_text_readouts ? StatSnapshot<TextReadout>(store)
                                           : StatSnapshot<TextReadout>()) {}

} // namespace Stats
} // namespace Envoy
