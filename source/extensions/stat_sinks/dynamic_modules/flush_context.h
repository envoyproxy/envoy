#pragma once

#include <limits>
#include <vector>

#include "envoy/stats/sink.h"
#include "envoy/stats/stats.h"

#include "source/common/stats/symbol_table.h"

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace DynamicModules {

/**
 * Per-flush snapshot handle passed to the module as the opaque snapshot pointer.
 *
 * The snapshot callbacks decode stat names directly into module-provided buffers. A small tag cache
 * `memoizes` the last metric's tags so a full per-metric tag read stays linear. This only borrows
 * the snapshot for the duration of the flush hook.
 */
struct DynamicModuleStatsSinkFlushContext {
  DynamicModuleStatsSinkFlushContext(Stats::MetricSnapshot& snapshot, Stats::TagSpan fixed_tags)
      : snapshot_(snapshot), fixed_tags_(fixed_tags) {}

  Stats::MetricSnapshot& snapshot_;
  // Tags that apply to every metric. They are reported before each metric's own tags, and borrow
  // the store's fixed tags for the duration of the flush hook.
  Stats::TagSpan fixed_tags_;

  // Caches the decoded tag StatNames of the most recently read metric. A module reads a metric's
  // tags in order, so `memoizing` the last metric collapses the per-index tag walks from O(T^2) to
  // O(T) for a full read. The StatNames borrow the metric and stay valid for the flush.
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

} // namespace DynamicModules
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy
