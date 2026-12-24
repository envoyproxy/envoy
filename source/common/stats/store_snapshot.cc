#include "source/common/stats/store_snapshot.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

#include "envoy/common/time.h"
#include "envoy/event/deferred_deletable.h"
#include "envoy/event/evwatch.h"
#include "envoy/event/schedulable_cb.h"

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

template <class StatType>
void eraseChunk(std::vector<RefcountPtr<StatType>>& remaining, size_t chunk_size) {
  const size_t new_size = remaining.size() > chunk_size ? remaining.size() - chunk_size : 0;
  remaining.erase(remaining.begin() + new_size, remaining.end());
}

// Drains remaining stat references on the main thread, one chunk per event-loop iteration, via a
// `SchedulableCallback` scheduled for the next iteration so the event loop polls ready I/O and
// fires expired timers between chunks. Registers as an `Evwatch::Observer` so dispatcher teardown
// mid-drain cancels the callback and releases any remaining stats before libevent teardown.
template <class StatType>
class ChunkedReleaser : public Event::Evwatch::Observer, public Event::DeferredDeletable {
public:
  static void start(std::vector<RefcountPtr<StatType>>&& remaining, Event::Dispatcher& dispatcher,
                    size_t chunk_size) {
    auto releaser = std::unique_ptr<ChunkedReleaser>(
        new ChunkedReleaser(std::move(remaining), dispatcher, chunk_size));
    ChunkedReleaser* raw = releaser.get();
    raw->arm(std::move(releaser));
  }

  void onPrepare(MonotonicTime, std::optional<MonotonicTime::duration>) override {}
  void onCheck(MonotonicTime) override {}

  void onClose() override {
    if (self_ == nullptr) {
      return;
    }
    auto self = std::move(self_);
    cb_.reset();
    remaining_.clear();
  }

private:
  ChunkedReleaser(std::vector<RefcountPtr<StatType>>&& remaining, Event::Dispatcher& dispatcher,
                  size_t chunk_size)
      : remaining_(std::move(remaining)), dispatcher_(dispatcher), chunk_size_(chunk_size) {}

  void arm(std::unique_ptr<ChunkedReleaser> self) {
    cb_ = dispatcher_.createSchedulableCallback([this]() { runChunk(); });
    if (cb_ == nullptr) {
      remaining_.clear();
      return;
    }
    self_ = std::move(self);
    dispatcher_.registerEvwatchObserver(*this);
    cb_->scheduleCallbackNextIteration();
  }

  void runChunk() {
    eraseChunk(remaining_, chunk_size_);
    if (!remaining_.empty()) {
      cb_->scheduleCallbackNextIteration();
      return;
    }
    // All stats are released. Move `self_` before unregistering so the `onClose()` invoked by
    // `EvwatchObserverManagerImpl::unregisterObserver()` is a no-op, and defer deleting `this`
    // (and `cb_`) until after `cb_` returns.
    auto self = std::move(self_);
    dispatcher_.unregisterEvwatchObserver(*this);
    dispatcher_.deferredDelete(std::move(self));
  }

  std::vector<RefcountPtr<StatType>> remaining_;
  Event::Dispatcher& dispatcher_;
  const size_t chunk_size_;
  Event::SchedulableCallbackPtr cb_;
  std::unique_ptr<ChunkedReleaser> self_;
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
  std::vector<RefcountPtr<StatType>> maybe_last;
  for (RefcountPtr<StatType>& stat : holds_) {
    if (!stat.resetIfNotLast()) {
      maybe_last.push_back(std::move(stat));
    }
  }
  holds_.clear();
  const size_t num_posted = maybe_last.size();
  if (num_posted > 0) {
    main_thread_dispatcher.post([remaining = std::move(maybe_last), &main_thread_dispatcher,
                                 effective_chunk_size]() mutable {
      eraseChunk(remaining, effective_chunk_size);
      if (!remaining.empty()) {
        ChunkedReleaser<StatType>::start(std::move(remaining), main_thread_dispatcher,
                                         effective_chunk_size);
      }
    });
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
