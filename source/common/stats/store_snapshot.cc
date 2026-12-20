#include "source/common/stats/store_snapshot.h"

namespace Envoy {
namespace Stats {

StoreSnapshot::StoreSnapshot(const Store& store, bool include_text_readouts) {
  // Each forEach*() holds the store's lock for its stat type while it runs, so every stat it visits
  // is alive, and the reference taken here keeps it alive after the lock is released.
  store.forEachCounter([this](size_t size) { reserve(counters_, size); },
                       [this](Counter& counter) { hold(counters_, counter); });
  store.forEachGauge([this](size_t size) { reserve(gauges_, size); },
                     [this](Gauge& gauge) { hold(gauges_, gauge); });
  store.forEachHistogram([this](size_t size) { reserve(histograms_, size); },
                         [this](ParentHistogram& histogram) { hold(histograms_, histogram); });
  if (include_text_readouts) {
    store.forEachTextReadout(
        [this](size_t size) { reserve(text_readouts_, size); },
        [this](TextReadout& text_readout) { hold(text_readouts_, text_readout); });
  }
}

template <class StatType> void StoreSnapshot::reserve(HeldStats<StatType>& held, size_t size) {
  held.holds_.reserve(size);
  held.refs_.reserve(size);
}

template <class StatType> void StoreSnapshot::hold(HeldStats<StatType>& held, StatType& stat) {
  held.holds_.push_back(RefcountPtr<StatType>(&stat));
  held.refs_.push_back(stat);
}

} // namespace Stats
} // namespace Envoy
