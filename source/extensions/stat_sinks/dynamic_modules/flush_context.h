#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "envoy/common/time.h"
#include "envoy/event/dispatcher.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/primitive_stats.h"
#include "envoy/stats/sink.h"
#include "envoy/stats/stats.h"

#include "source/common/stats/symbol_table.h"

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace DynamicModules {

/**
 * Values copied when a module retains a snapshot, indexed like the snapshot's collections. The
 * snapshot callbacks read these instead of the live stats for a retained snapshot, so the module
 * sees one point in time and never races the main thread's histogram merge.
 */
struct DynamicModuleStatsSinkFrozenValues {
  std::vector<uint64_t> counter_values_;
  std::vector<uint64_t> gauge_values_;
  std::vector<std::string> text_readout_values_;
  std::vector<uint64_t> histogram_sample_counts_;
  std::vector<double> histogram_sample_sums_;
  // Histogram h's buckets are [histogram_bucket_offsets_[h], histogram_bucket_offsets_[h + 1]) in
  // the two flat arrays below, so a flush allocates three bucket vectors in total rather than two
  // per histogram.
  std::vector<size_t> histogram_bucket_offsets_;
  std::vector<double> histogram_bucket_bounds_;
  std::vector<uint64_t> histogram_bucket_counts_;
};

class DynamicModuleStatsSinkRetainedSnapshot;

/**
 * Snapshot handle passed to the module as the opaque snapshot pointer.
 *
 * The flush hook gets a handle that borrows the flush snapshot and is valid only during that hook.
 * envoy_dynamic_module_callback_stat_sink_snapshot_retain returns a handle owned by a
 * DynamicModuleStatsSinkRetainedSnapshot, which serves as its snapshot and supplies the values
 * copied at retain time. The snapshot callbacks decode stat names directly into module-provided
 * buffers. A small tag cache `memoizes` the last metric's tags so a full per-metric tag read stays
 * linear.
 */
struct DynamicModuleStatsSinkFlushContext {
  DynamicModuleStatsSinkFlushContext(Stats::MetricSnapshot& snapshot, Stats::TagSpan fixed_tags,
                                     Event::Dispatcher& main_thread_dispatcher)
      : snapshot_(snapshot), fixed_tags_(fixed_tags),
        main_thread_dispatcher_(main_thread_dispatcher) {}
  DynamicModuleStatsSinkFlushContext(Stats::MetricSnapshot& snapshot, Stats::TagSpan fixed_tags,
                                     Event::Dispatcher& main_thread_dispatcher,
                                     const DynamicModuleStatsSinkFrozenValues& frozen,
                                     DynamicModuleStatsSinkRetainedSnapshot& owner)
      : snapshot_(snapshot), fixed_tags_(fixed_tags),
        main_thread_dispatcher_(main_thread_dispatcher), frozen_(&frozen), owner_(&owner) {}

  Stats::MetricSnapshot& snapshot_;
  // Tags that apply to every metric. They are reported before each metric's own tags. For the
  // flush hook's handle they borrow the store's fixed tags for the duration of the hook; for a
  // retained snapshot they borrow the snapshot's own copy.
  Stats::TagSpan fixed_tags_;
  // The dispatcher of the main thread, on which a retained snapshot released on another thread is
  // deleted.
  Event::Dispatcher& main_thread_dispatcher_;
  // Set only for a retained snapshot.
  const DynamicModuleStatsSinkFrozenValues* frozen_ = nullptr;
  DynamicModuleStatsSinkRetainedSnapshot* owner_ = nullptr;

  // Caches the decoded tag StatNames of the most recently read metric. A module reads a metric's
  // tags in order, so `memoizing` the last metric collapses the per-index tag walks from O(T^2) to
  // O(T) for a full read. The StatNames borrow the metric, which the snapshot keeps alive.
  const Stats::Metric* cached_metric_ = nullptr;
  std::vector<Stats::StatNameTag> cached_tags_;
  // The fixed tags whose names the cached metric does not already use. They are reported before
  // cached_tags_. The pointers borrow fixed_tags_.
  std::vector<const Stats::Tag*> cached_fixed_tags_;

  // Marks an own tag name that matches no fixed tag in tag_name_to_fixed_index_.
  static constexpr size_t kNoFixedTagMatch = std::numeric_limits<size_t>::max();
  // Maps each own tag name seen in this snapshot to the index in fixed_tags_ of the fixed tag with
  // the same name, or kNoFixedTagMatch. Each distinct tag name is then decoded once per snapshot
  // rather than once per metric. The StatNames borrow the metrics, which the snapshot keeps alive.
  Stats::StatNameHashMap<size_t> tag_name_to_fixed_index_;
};

/**
 * A snapshot a module kept past its flush hook. It holds a reference on every stat, the same way
 * Envoy's own per-flush snapshot does, so stat names and tags stay readable on any thread after the
 * flush returns. Values are copied at retain time into DynamicModuleStatsSinkFrozenValues.
 *
 * It is created by envoy_dynamic_module_callback_stat_sink_snapshot_retain, on the main thread from
 * the flush hook's handle or on any thread from another retained handle, and deleted on the main
 * thread once the module releases it with envoy_dynamic_module_callback_stat_sink_snapshot_release,
 * which the module may call on any thread. Reads after construction only touch the frozen values
 * and the immutable name and tag storage of the referenced stats, so one thread at a time may read
 * it anywhere.
 *
 * Its references may be the last ones to stats whose scopes were removed or that were evicted, and
 * stats must be destroyed on the main thread while stats threading is active. So a release on any
 * other thread posts the deletion to the main thread.
 */
class DynamicModuleStatsSinkRetainedSnapshot : public Stats::MetricSnapshot {
public:
  // `source` is either the flush hook's handle, in which case this must run on the main thread
  // during that hook, or another retained snapshot's handle, in which case it may run on whichever
  // thread holds that handle.
  explicit DynamicModuleStatsSinkRetainedSnapshot(DynamicModuleStatsSinkFlushContext& source);
  // context_ points back into this object, so it must never be copied.
  DynamicModuleStatsSinkRetainedSnapshot(const DynamicModuleStatsSinkRetainedSnapshot&) = delete;
  DynamicModuleStatsSinkRetainedSnapshot&
  operator=(const DynamicModuleStatsSinkRetainedSnapshot&) = delete;

  // Stats::MetricSnapshot
  const std::vector<CounterSnapshot>& counters() override { return counters_; }
  const std::vector<std::reference_wrapper<const Stats::Gauge>>& gauges() override {
    return gauges_;
  }
  const std::vector<std::reference_wrapper<const Stats::ParentHistogram>>& histograms() override {
    return histograms_;
  }
  const std::vector<std::reference_wrapper<const Stats::TextReadout>>& textReadouts() override {
    return text_readouts_;
  }
  // Host stats are not exposed through the module ABI, so a retained snapshot keeps none.
  const std::vector<Stats::PrimitiveCounterSnapshot>& hostCounters() override {
    return host_counters_;
  }
  const std::vector<Stats::PrimitiveGaugeSnapshot>& hostGauges() override { return host_gauges_; }
  SystemTime snapshotTime() const override { return snapshot_time_; }

  DynamicModuleStatsSinkFlushContext& context() { return context_; }

private:
  std::vector<Stats::CounterSharedPtr> snapped_counters_;
  std::vector<CounterSnapshot> counters_;
  std::vector<Stats::GaugeSharedPtr> snapped_gauges_;
  std::vector<std::reference_wrapper<const Stats::Gauge>> gauges_;
  std::vector<Stats::ParentHistogramSharedPtr> snapped_histograms_;
  std::vector<std::reference_wrapper<const Stats::ParentHistogram>> histograms_;
  std::vector<Stats::TextReadoutSharedPtr> snapped_text_readouts_;
  std::vector<std::reference_wrapper<const Stats::TextReadout>> text_readouts_;
  const std::vector<Stats::PrimitiveCounterSnapshot> host_counters_;
  const std::vector<Stats::PrimitiveGaugeSnapshot> host_gauges_;
  const SystemTime snapshot_time_;
  // A copy of the source's fixed tags, since the store's span is only valid during the flush. It
  // is declared before context_, which borrows it.
  const Stats::TagVector fixed_tags_;
  DynamicModuleStatsSinkFrozenValues frozen_;
  DynamicModuleStatsSinkFlushContext context_;
};

} // namespace DynamicModules
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy
