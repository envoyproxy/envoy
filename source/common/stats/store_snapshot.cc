#include "source/common/stats/store_snapshot.h"

#include <algorithm>
#include <list>
#include <memory>
#include <optional>
#include <utility>

#include "envoy/common/time.h"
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
// from the same store targeting the same dispatcher coalesce into one queue and share a
// per-iteration chunk budget, while completed or destroyed dispatchers leave no strong references
// behind.
// Lock order everywhere: `ReleaseQueueRegistry::mutex_` before `ReleaseQueue::mutex_`.
class ReleaseQueueRegistry : public SnapshotReleaseRegistry,
                             public std::enable_shared_from_this<ReleaseQueueRegistry> {
public:
  void enqueue(Event::Dispatcher& dispatcher, std::vector<RefcountPtr<Metric>>&& stats,
               size_t chunk_size) override;

  void eraseIfExpired(Event::Dispatcher& dispatcher) {
    absl::MutexLock reg_lock(mutex_);
    auto it = queues_.find(&dispatcher);
    if (it != queues_.end() && it->second.expired()) {
      queues_.erase(it);
    }
  }

  void eraseIfSameLocked(Event::Dispatcher& dispatcher, const std::weak_ptr<ReleaseQueue>& self)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    auto it = queues_.find(&dispatcher);
    if (it != queues_.end() && !it->second.owner_before(self) && !self.owner_before(it->second)) {
      queues_.erase(it);
    }
  }

  absl::Mutex mutex_;
  absl::flat_hash_map<Event::Dispatcher*, std::weak_ptr<ReleaseQueue>>
      queues_ ABSL_GUARDED_BY(mutex_);
};

// Maximum number of `RefcountPtr` entries stored in a single pending block so reclaiming drained
// blocks stays bounded even when a single snapshot contains millions of evicted stats.
constexpr size_t kMaxPendingBlockSize = 1024;

using PendingBlocks = std::list<std::vector<RefcountPtr<Metric>>>;

// Per-dispatcher queue that drains pending stat references oldest-first on the main thread, one
// chunk per event-loop iteration, via a `SchedulableCallback` scheduled for the next iteration so
// the event loop polls ready I/O and fires expired timers between chunks. Registers as an
// `Evwatch::Observer` to preserve the consumed per-iteration budget until the next poll
// (`onPrepare`) even if the queue empties mid-iteration, and so dispatcher teardown (`onClose`)
// cancels the callback and releases any remaining stats before libevent teardown.
class ReleaseQueue : public Event::Evwatch::Observer,
                     public std::enable_shared_from_this<ReleaseQueue> {
public:
  ReleaseQueue(std::shared_ptr<ReleaseQueueRegistry> registry, Event::Dispatcher& dispatcher,
               PendingBlocks&& blocks, size_t count, size_t chunk_size)
      : registry_(std::move(registry)), dispatcher_(dispatcher), pending_(std::move(blocks)),
        pending_count_(count), chunk_size_(chunk_size) {}

  ~ReleaseQueue() override { registry_->eraseIfExpired(dispatcher_); }

  void append(PendingBlocks&& blocks, size_t count, size_t chunk_size, bool& need_post) {
    absl::MutexLock queue_lock(mutex_);
    pending_count_ += count;
    pending_.splice(pending_.end(), blocks);
    chunk_size_ = std::min(chunk_size_, chunk_size);
    if (!drain_scheduled_) {
      drain_scheduled_ = true;
      need_post = true;
    }
  }

  void onPost() {
    auto keep_alive = shared_from_this();
    drain();
  }

  void onPrepare(MonotonicTime, std::optional<MonotonicTime::duration>) override {
    auto keep_alive = shared_from_this();
    drained_this_iteration_ = 0;
    if (retire(/*require_unscheduled=*/true)) {
      observer_registered_ = false;
      auto observer_ref = std::move(observer_keep_alive_);
      cb_.reset();
      dispatcher_.unregisterEvwatchObserver(*this);
    }
  }

  void onCheck(MonotonicTime) override {}

  void onClose() override {
    PendingBlocks to_clear;
    {
      absl::MutexLock reg_lock(registry_->mutex_);
      absl::MutexLock queue_lock(mutex_);
      to_clear.swap(pending_);
      front_offset_ = 0;
      pending_count_ = 0;
      drain_scheduled_ = false;
      registry_->eraseIfSameLocked(dispatcher_, weak_from_this());
    }
    observer_registered_ = false;
    auto keep_alive = std::move(observer_keep_alive_);
    cb_.reset();
    to_clear.clear();
  }

private:
  void onNextIteration() {
    auto keep_alive = shared_from_this();
    // `cb_` is only scheduled for the next event-loop iteration while `drain_scheduled_` is true,
    // so no `onPost()` can run before it in that iteration. Resetting here also keeps mock
    // dispatchers that invoke `cb_` without calling `onPrepare()` working.
    drained_this_iteration_ = 0;
    drain();
  }

  void drain() {
    drainAvailableBudget();
    ensureObserverRegistered();
    bool idle = false;
    {
      absl::MutexLock queue_lock(mutex_);
      if (pending_.empty()) {
        drain_scheduled_ = false;
        idle = true;
      }
    }
    if (idle) {
      return;
    }
    scheduleNextIteration();
  }

  void ensureObserverRegistered() {
    if (!observer_registered_) {
      observer_keep_alive_ = shared_from_this();
      observer_registered_ = true;
      dispatcher_.registerEvwatchObserver(*this);
    }
  }

  void scheduleNextIteration() {
    if (cb_ == nullptr) {
      cb_ = dispatcher_.createSchedulableCallback([this]() { onNextIteration(); });
      if (cb_ == nullptr) {
        drainSync();
        return;
      }
    }
    cb_->scheduleCallbackNextIteration();
  }

  void drainSync() {
    do {
      PendingBlocks to_clear;
      {
        absl::MutexLock queue_lock(mutex_);
        to_clear.swap(pending_);
        front_offset_ = 0;
        pending_count_ = 0;
      }
      to_clear.clear();
    } while (!retire(/*require_unscheduled=*/false));
    observer_registered_ = false;
    auto observer_ref = std::move(observer_keep_alive_);
    dispatcher_.unregisterEvwatchObserver(*this);
  }

  void drainAvailableBudget() {
    std::vector<RefcountPtr<Metric>> batch;
    PendingBlocks drained_blocks;
    {
      absl::MutexLock queue_lock(mutex_);
      const size_t budget =
          chunk_size_ > drained_this_iteration_ ? chunk_size_ - drained_this_iteration_ : 0;
      const size_t count = std::min(pending_count_, budget);
      batch.reserve(count);
      while (batch.size() < count) {
        std::vector<RefcountPtr<Metric>>& front = pending_.front();
        const size_t avail = front.size() - front_offset_;
        const size_t take = std::min(avail, count - batch.size());
        for (size_t i = 0; i < take; ++i) {
          batch.push_back(std::move(front[front_offset_++]));
        }
        if (front_offset_ == front.size()) {
          drained_blocks.splice(drained_blocks.end(), pending_, pending_.begin());
          front_offset_ = 0;
        }
      }
      pending_count_ -= count;
    }
    drained_this_iteration_ += batch.size();
    drained_blocks.clear();
    batch.clear();
  }

  bool retire(bool require_unscheduled) {
    absl::MutexLock reg_lock(registry_->mutex_);
    absl::MutexLock queue_lock(mutex_);
    if (!pending_.empty() || (require_unscheduled && drain_scheduled_)) {
      return false;
    }
    drain_scheduled_ = false;
    registry_->eraseIfSameLocked(dispatcher_, weak_from_this());
    return true;
  }

  std::shared_ptr<ReleaseQueueRegistry> registry_;
  Event::Dispatcher& dispatcher_;
  absl::Mutex mutex_;
  PendingBlocks pending_ ABSL_GUARDED_BY(mutex_);
  size_t front_offset_ ABSL_GUARDED_BY(mutex_){0};
  size_t pending_count_ ABSL_GUARDED_BY(mutex_){0};
  size_t chunk_size_ ABSL_GUARDED_BY(mutex_);
  bool drain_scheduled_ ABSL_GUARDED_BY(mutex_){true};

  // Main-thread-only state.
  size_t drained_this_iteration_{0};
  bool observer_registered_{false};
  Event::SchedulableCallbackPtr cb_;
  std::shared_ptr<ReleaseQueue> observer_keep_alive_;
};

void ReleaseQueueRegistry::enqueue(Event::Dispatcher& dispatcher,
                                   std::vector<RefcountPtr<Metric>>&& stats, size_t chunk_size) {
  ASSERT(!stats.empty());
  const size_t total_stats = stats.size();
  // Slice large snapshots into bounded blocks before taking any lock so splicing into `pending_` is
  // O(1) under lock and reclaiming drained blocks stays O(chunk_size) per main-thread iteration.
  PendingBlocks blocks;
  if (total_stats <= kMaxPendingBlockSize) {
    blocks.push_back(std::move(stats));
  } else {
    for (size_t offset = 0; offset < total_stats; offset += kMaxPendingBlockSize) {
      const size_t block_size = std::min(kMaxPendingBlockSize, total_stats - offset);
      std::vector<RefcountPtr<Metric>> block;
      block.reserve(block_size);
      for (size_t i = 0; i < block_size; ++i) {
        block.push_back(std::move(stats[offset + i]));
      }
      blocks.push_back(std::move(block));
    }
    stats.clear();
  }

  // Declared outside the registry lock scope so that if dispatcher teardown drops the last other
  // owner after `weak_ptr::lock()` succeeds, `~ReleaseQueue()` runs after `mutex_` is released
  // rather than deadlocking on the same non-reentrant mutex.
  std::shared_ptr<ReleaseQueue> queue;
  bool need_post = false;
  {
    absl::MutexLock reg_lock(mutex_);
    if (auto it = queues_.find(&dispatcher); it != queues_.end()) {
      queue = it->second.lock();
    }
    if (queue != nullptr) {
      queue->append(std::move(blocks), total_stats, chunk_size, need_post);
    } else {
      queue = std::make_shared<ReleaseQueue>(shared_from_this(), dispatcher, std::move(blocks),
                                             total_stats, chunk_size);
      queues_[&dispatcher] = queue;
      need_post = true;
    }
  }
  if (need_post) {
    dispatcher.post([queue = std::move(queue)]() { queue->onPost(); });
  }
}

} // namespace

SnapshotReleaseRegistrySharedPtr createSnapshotReleaseRegistry() {
  return std::make_shared<ReleaseQueueRegistry>();
}

template <class StatType>
StatSnapshot<StatType>::StatSnapshot(const Store& store)
    : release_registry_(store.snapshotReleaseRegistry()) {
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
    RELEASE_ASSERT(release_registry_ != nullptr,
                   "a store whose stats can be deleted must have a SnapshotReleaseRegistry");
    release_registry_->enqueue(main_thread_dispatcher, std::move(maybe_last), effective_chunk_size);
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
