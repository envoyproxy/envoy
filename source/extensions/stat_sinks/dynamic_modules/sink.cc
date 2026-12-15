#include "source/extensions/stat_sinks/dynamic_modules/sink.h"

#include <vector>

#include "source/common/common/assert.h"
#include "source/extensions/stat_sinks/dynamic_modules/flush_context.h"

#include "absl/cleanup/cleanup.h"

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace DynamicModules {

DynamicModuleStatsSink::DynamicModuleStatsSink(DynamicModuleStatsSinkConfigSharedPtr config)
    : config_(std::move(config)) {}

void DynamicModuleStatsSink::flush(Stats::MetricSnapshot& snapshot, Stats::TagSpan fixed_tags) {
  ASSERT(config_->on_flush_ != nullptr);
  DynamicModuleStatsSinkFlushContext context(snapshot, fixed_tags,
                                             config_->main_thread_dispatcher_);
  config_->on_flush_(config_->in_module_config_, &context);
}

// The histogram sample hook only reports the flat stat name, so the fixed tags are not used.
void DynamicModuleStatsSink::onHistogramComplete(const Stats::Histogram& histogram, uint64_t value,
                                                 Stats::TagSpan) {
  // The config members are written once during config creation on the main thread
  // before any worker thread starts, so reading them here needs no synchronization.
  ASSERT(config_->on_histogram_complete_ != nullptr);
  // A module may record a histogram from inside on_histogram_complete, which re-enters this
  // function on the same thread. The outermost call reuses a thread local buffer so the common case
  // does not allocate, while a re-entrant call uses its own local buffer so it never clobbers the
  // name the outer callback is still reading.
  thread_local std::vector<char> reusable_name_buffer;
  thread_local bool reusable_name_buffer_in_use = false;
  std::vector<char> local_name_buffer;
  const bool use_reusable = !reusable_name_buffer_in_use;
  std::vector<char>& histogram_name_buffer =
      use_reusable ? reusable_name_buffer : local_name_buffer;
  reusable_name_buffer_in_use = true;
  const absl::Cleanup release_reusable_name_buffer = [use_reusable] {
    if (use_reusable) {
      reusable_name_buffer_in_use = false;
    }
  };
  const auto& symbol_table = histogram.constSymbolTable();
  const auto stat_name = histogram.statName();
  // Serialize into the buffer and retry only when it must grow, so the common case walks the
  // symbol table once instead of once to size and once to fill.
  const size_t required_size = symbol_table.serializeToBuffer(
      stat_name, histogram_name_buffer.data(), histogram_name_buffer.size());
  if (required_size > histogram_name_buffer.size()) {
    histogram_name_buffer.resize(required_size);
    symbol_table.serializeToBuffer(stat_name, histogram_name_buffer.data(),
                                   histogram_name_buffer.size());
  }
  envoy_dynamic_module_type_envoy_buffer name_buf = {.ptr = histogram_name_buffer.data(),
                                                     .length = required_size};
  config_->on_histogram_complete_(config_->in_module_config_, name_buf, value);
}

} // namespace DynamicModules
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy
