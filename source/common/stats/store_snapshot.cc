#include "source/common/stats/store_snapshot.h"

#include <algorithm>
#include <utility>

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

// Releases up to `chunk_size` stats from the tail of `remaining` in one main-thread post callback,
// re-posting any remainder so per-callback work stays bounded and other queued posts, active
// callbacks, and watchdog touches can interleave between chunks.
template <class StatType>
void postReleaseChunk(std::vector<RefcountPtr<StatType>>&& remaining,
                      Event::Dispatcher& main_thread_dispatcher, size_t chunk_size) {
  main_thread_dispatcher.post(
      [remaining = std::move(remaining), &main_thread_dispatcher, chunk_size]() mutable {
        const size_t new_size = remaining.size() > chunk_size ? remaining.size() - chunk_size : 0;
        remaining.erase(remaining.begin() + new_size, remaining.end());
        if (!remaining.empty()) {
          postReleaseChunk(std::move(remaining), main_thread_dispatcher, chunk_size);
        }
      });
}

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
    postReleaseChunk(std::move(maybe_last), main_thread_dispatcher, effective_chunk_size);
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
