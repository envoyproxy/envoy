// NOLINT(namespace-envoy)

// This file provides host-side implementations for ABI callbacks specific to bootstrap extensions.

#include <string>
#include <vector>

#include "envoy/server/admin.h"
#include "envoy/stats/store.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/thread.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/utility.h"
#include "source/extensions/bootstrap/dynamic_modules/extension.h"
#include "source/extensions/bootstrap/dynamic_modules/extension_config.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/str_cat.h"

using Envoy::Extensions::Bootstrap::DynamicModules::ConfigSnapshot;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleBootstrapExtension;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleBootstrapExtensionConfig;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleBootstrapExtensionConfigScheduler;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleBootstrapExtensionTimer;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleClusterWriter;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleFilterChainConfigWriter;
using Envoy::Extensions::Bootstrap::DynamicModules::DynamicModuleListenerWriter;
using Envoy::Extensions::DynamicModules::MetricRegistry;

namespace {

// Serializes a metric name into the reused buffer and returns a view over it. This avoids the
// std::string that Metric::name() allocates on every call. The view is valid until the buffer is
// next written on the same thread.
absl::string_view serializeMetricName(const Envoy::Stats::Metric& metric,
                                      std::vector<char>& buffer) {
  const Envoy::Stats::SymbolTable& symbol_table = metric.constSymbolTable();
  const Envoy::Stats::StatName stat_name = metric.statName();
  size_t required = symbol_table.serializeToBuffer(stat_name, buffer.data(), buffer.size());
  if (required > buffer.size()) {
    buffer.resize(required);
    symbol_table.serializeToBuffer(stat_name, buffer.data(), buffer.size());
  }
  return absl::string_view(buffer.data(), required);
}

// The serialized names and the values of a store's counters or gauges, copied so that a module can
// iterate them with no stats lock held, and without holding references to the stats.
struct StatNamesAndValues {
  struct Entry {
    size_t name_offset;
    size_t name_size;
    uint64_t value;
  };
  std::string names;
  std::vector<Entry> entries;
};

// Copies the names and values of the stats that `for_each`, such as `Store::forEachCounter`,
// visits. The store's lock is held only while copying.
template <class StatType>
StatNamesAndValues
copyNamesAndValues(const Envoy::Stats::Store& store,
                   void (Envoy::Stats::Store::*for_each)(Envoy::Stats::SizeFn,
                                                         Envoy::Stats::StatFn<StatType>) const) {
  StatNamesAndValues copy;
  std::vector<char> name_buffer;
  (store.*for_each)([&copy](size_t size) { copy.entries.reserve(size); },
                    [&copy, &name_buffer](StatType& stat) {
                      const absl::string_view name = serializeMetricName(stat, name_buffer);
                      copy.entries.push_back({copy.names.size(), name.size(), stat.value()});
                      copy.names.append(name.data(), name.size());
                    });
  return copy;
}

// Calls `iterator_fn` with each copied name and value, until it returns Stop.
template <class IteratorFn>
void iterateNamesAndValues(const StatNamesAndValues& copy, IteratorFn iterator_fn,
                           void* user_data) {
  for (const StatNamesAndValues::Entry& entry : copy.entries) {
    envoy_dynamic_module_type_envoy_buffer name_buf{copy.names.data() + entry.name_offset,
                                                    entry.name_size};
    if (iterator_fn(name_buf, entry.value, user_data) ==
        envoy_dynamic_module_type_stats_iteration_action_Stop) {
      break;
    }
  }
}

} // namespace

extern "C" {

envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr
envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return new DynamicModuleBootstrapExtensionConfigScheduler(config->scheduler_target_);
}

void envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(
    envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr
        scheduler_module_ptr) {
  delete static_cast<DynamicModuleBootstrapExtensionConfigScheduler*>(scheduler_module_ptr);
}

void envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(
    envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  auto* scheduler =
      static_cast<DynamicModuleBootstrapExtensionConfigScheduler*>(scheduler_module_ptr);
  scheduler->commit(event_id);
}

// -------------------- Init Manager Callbacks --------------------

void envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    // Envoy cannot finish initializing without the signal, so deliver it on the main thread.
    config->postSignalInitComplete();
    return;
  }
  config->signalInitComplete();
}

// -------------------- HTTP Callout Callbacks --------------------

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_bootstrap_extension_http_callout(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    uint64_t* callout_id_out, envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);

  // Build the HTTP request message.
  Envoy::Http::RequestHeaderMapPtr header_map = Envoy::Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; ++i) {
    header_map->addCopy(
        Envoy::Http::LowerCaseString(std::string(headers[i].key_ptr, headers[i].key_length)),
        std::string(headers[i].value_ptr, headers[i].value_length));
  }

  // Check required headers.
  if (header_map->Path() == nullptr || header_map->Method() == nullptr ||
      header_map->Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  Envoy::Http::RequestMessagePtr message =
      std::make_unique<Envoy::Http::RequestMessageImpl>(std::move(header_map));

  if (body.length > 0 && body.ptr != nullptr) {
    message->body().add(absl::string_view(body.ptr, body.length));
  }

  return config->sendHttpCallout(callout_id_out,
                                 absl::string_view(cluster_name.ptr, cluster_name.length),
                                 std::move(message), timeout_milliseconds);
}

// -------------------- Stats Access Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, uint64_t* value_ptr) {
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  Envoy::Stats::Store& stats_store = extension->statsStore();
  const absl::string_view name_view(name.ptr, name.length);

  // Use iterate() instead of forEachCounter() to enable early exit once the stat is found.
  thread_local std::vector<char> name_buffer;
  bool found = false;
  Envoy::Stats::IterateFn<Envoy::Stats::Counter> counter_callback =
      [&name_view, &found, value_ptr](Envoy::Stats::Counter& counter) -> bool {
    if (serializeMetricName(counter, name_buffer) == name_view) {
      *value_ptr = counter.value();
      found = true;
      return false; // Stop iteration.
    }
    return true; // Continue iteration.
  };
  stats_store.iterate(counter_callback);
  return found;
}

bool envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, uint64_t* value_ptr) {
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  Envoy::Stats::Store& stats_store = extension->statsStore();
  const absl::string_view name_view(name.ptr, name.length);

  // Use iterate() instead of forEachGauge() to enable early exit once the stat is found.
  thread_local std::vector<char> name_buffer;
  bool found = false;
  Envoy::Stats::IterateFn<Envoy::Stats::Gauge> gauge_callback =
      [&name_view, &found, value_ptr](Envoy::Stats::Gauge& gauge) -> bool {
    if (serializeMetricName(gauge, name_buffer) == name_view) {
      *value_ptr = gauge.value();
      found = true;
      return false; // Stop iteration.
    }
    return true; // Continue iteration.
  };
  stats_store.iterate(gauge_callback);
  return found;
}

bool envoy_dynamic_module_callback_bootstrap_extension_get_histogram_summary(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, uint64_t* sample_count_ptr,
    double* sample_sum_ptr) {
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  Envoy::Stats::Store& stats_store = extension->statsStore();
  const absl::string_view name_view(name.ptr, name.length);

  thread_local std::vector<char> name_buffer;
  bool found = false;
  stats_store.forEachHistogram(
      [](size_t) {},
      [&name_view, &found, sample_count_ptr, sample_sum_ptr](Envoy::Stats::ParentHistogram& hist) {
        if (!found && serializeMetricName(hist, name_buffer) == name_view) {
          const auto& stats = hist.cumulativeStatistics();
          *sample_count_ptr = stats.sampleCount();
          *sample_sum_ptr = stats.sampleSum();
          found = true;
        }
      });
  return found;
}

void envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_counter_iterator_fn iterator_fn, void* user_data) {
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  Envoy::Stats::Store& stats_store = extension->statsStore();

  // Iterate a copy of the counters' names and values. The module callback then runs without the
  // allocator lock held, so a stats call from it cannot deadlock on that non-recursive lock, and
  // with no references to the counters, which would otherwise be released on the module's thread.
  iterateNamesAndValues(copyNamesAndValues(stats_store, &Envoy::Stats::Store::forEachCounter),
                        iterator_fn, user_data);
}

void envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_gauge_iterator_fn iterator_fn, void* user_data) {
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  Envoy::Stats::Store& stats_store = extension->statsStore();

  // Iterate a copy of the gauges' names and values, as iterate_counters does.
  iterateNamesAndValues(copyNamesAndValues(stats_store, &Envoy::Stats::Store::forEachGauge),
                        iterator_fn, user_data);
}

void envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_bootstrap_active_resource_kind kind,
    envoy_dynamic_module_type_bootstrap_active_resource_name_fn name_fn, void* user_data) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names must "
                 "be called on the main thread");
    return;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  config->getActiveResourceNames(kind, [name_fn, user_data](absl::string_view name) {
    envoy_dynamic_module_type_envoy_buffer name_buffer{const_cast<char*>(name.data()), name.size()};
    name_fn(name_buffer, user_data);
  });
}

// -------------------- Stats Definition and Update Callbacks --------------------

} // extern "C"

namespace {

// Builds the tag vector using a caller-owned stack-local pool so the registry's shared stat name
// pool is not mutated from worker threads. Returned tags borrow storage from `dynamic_pool`.
Envoy::Stats::StatNameTagVector buildTagsForBootstrapMetric(
    Envoy::Stats::StatNameDynamicPool& dynamic_pool, const Envoy::Stats::StatNameVec& label_names,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length) {
  ASSERT(label_values_length == label_names.size());
  Envoy::Stats::StatNameTagVector tags;
  tags.reserve(label_values_length);
  for (size_t i = 0; i < label_values_length; i++) {
    absl::string_view label_value_view(label_values[i].ptr, label_values[i].length);
    auto label_value = dynamic_pool.add(label_value_view);
    tags.push_back(Envoy::Stats::StatNameTag(label_names[i], label_value));
  }
  return tags;
}

} // namespace

extern "C" {

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* counter_id_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Counter& c =
        Envoy::Stats::Utility::counterFromStatNames(config->metrics().scope(), {main_stat_name});
    *counter_id_ptr = config->metrics().addCounter(MetricRegistry::CounterHandle(c));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *counter_id_ptr = config->metrics().addCounterVec(
      MetricRegistry::CounterVecHandle(main_stat_name, std::move(label_names_vec)));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);

  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto counter = config->metrics().getCounterById(id);
    if (!counter.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    counter->add(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto counter = config->metrics().getCounterVecById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != counter->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForBootstrapMetric(dynamic_pool, counter->labelNames(), label_values,
                                          label_values_length);
  counter->add(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* gauge_id_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);
  Envoy::Stats::Gauge::ImportMode import_mode = Envoy::Stats::Gauge::ImportMode::Accumulate;

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Gauge& g = Envoy::Stats::Utility::gaugeFromStatNames(
        config->metrics().scope(), {main_stat_name}, import_mode);
    *gauge_id_ptr = config->metrics().addGauge(MetricRegistry::GaugeHandle(g));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *gauge_id_ptr = config->metrics().addGaugeVec(
      MetricRegistry::GaugeVecHandle(main_stat_name, std::move(label_names_vec), import_mode));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->set(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForBootstrapMetric(dynamic_pool, gauge->labelNames(), label_values,
                                          label_values_length);
  gauge->set(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->increase(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForBootstrapMetric(dynamic_pool, gauge->labelNames(), label_values,
                                          label_values_length);
  gauge->increase(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->decrease(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForBootstrapMetric(dynamic_pool, gauge->labelNames(), label_values,
                                          label_values_length);
  gauge->decrease(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* histogram_id_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(name_view);
  Envoy::Stats::Histogram::Unit unit = Envoy::Stats::Histogram::Unit::Unspecified;

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Envoy::Stats::Histogram& h = Envoy::Stats::Utility::histogramFromStatNames(
        config->metrics().scope(), {main_stat_name}, unit);
    *histogram_id_ptr = config->metrics().addHistogram(MetricRegistry::HistogramHandle(h));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(config->metrics().statNamePool().add(label_name_view));
  }
  *histogram_id_ptr = config->metrics().addHistogramVec(
      MetricRegistry::HistogramVecHandle(main_stat_name, std::move(label_names_vec), unit));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto histogram = config->metrics().getHistogramById(id);
    if (!histogram.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    histogram->recordValue(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto histogram = config->metrics().getHistogramVecById(id);
  if (!histogram.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != histogram->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForBootstrapMetric(dynamic_pool, histogram->labelNames(), label_values,
                                          label_values_length);
  histogram->recordValue(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

// -------------------- Timer Callbacks --------------------

envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr
envoy_dynamic_module_callback_bootstrap_extension_timer_new(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);

  // Allocate the timer wrapper first so we can capture a stable heap pointer in the callback.
  auto* timer_wrapper = new DynamicModuleBootstrapExtensionTimer(config->weak_from_this());
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return static_cast<void*>(timer_wrapper);
  }

  // Create the timer on the main thread dispatcher. The callback captures a weak_ptr to the config
  // to safely handle the case where the config is destroyed before the timer fires. The
  // timer_wrapper raw pointer is captured by value (copied) and is stable since it is
  // heap-allocated and its lifetime is managed by the module via timer_new/timer_delete.
  auto envoy_timer = config->main_thread_dispatcher_.createTimer(
      [weak_config = config->weak_from_this(), timer_wrapper]() {
        if (auto config_shared = weak_config.lock()) {
          if (config_shared->in_module_config_ != nullptr &&
              config_shared->on_bootstrap_extension_timer_fired_ != nullptr) {
            config_shared->on_bootstrap_extension_timer_fired_(config_shared->thisAsVoidPtr(),
                                                               config_shared->in_module_config_,
                                                               static_cast<void*>(timer_wrapper));
          }
        }
      });

  timer_wrapper->setTimer(std::move(envoy_timer));
  return static_cast<void*>(timer_wrapper);
}

void envoy_dynamic_module_callback_bootstrap_extension_timer_enable(
    envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr timer_ptr,
    uint64_t delay_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleBootstrapExtensionTimer*>(timer_ptr)->timer();
  if (timer.has_value()) {
    timer->enableTimer(std::chrono::milliseconds(delay_milliseconds));
  }
}

void envoy_dynamic_module_callback_bootstrap_extension_timer_disable(
    envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleBootstrapExtensionTimer*>(timer_ptr)->timer();
  if (timer.has_value()) {
    timer->disableTimer();
  }
}

bool envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(
    envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleBootstrapExtensionTimer*>(timer_ptr)->timer();
  return timer.has_value() && timer->enabled();
}

void envoy_dynamic_module_callback_bootstrap_extension_timer_delete(
    envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr timer_ptr) {
  using namespace Envoy;
  // The underlying `Event::Timer` is removed from the dispatcher's timer list in its destructor,
  // which is only safe on the dispatcher thread. The previous `ASSERT_IS_MAIN_OR_TEST_THREAD` is
  // compiled out under NDEBUG, so guard explicitly and skip the deletion to avoid corrupting the
  // timer list.
  if (!Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_bootstrap_extension_timer_delete must be called "
                 "on the main thread");
    return;
  }
  delete static_cast<DynamicModuleBootstrapExtensionTimer*>(timer_ptr);
}

// -------------------- File Watcher Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer path, uint32_t events) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);

  // Create a new filesystem watcher for this path. Envoy owns the watcher lifetime.
  auto envoy_watcher = config->main_thread_dispatcher_.createFilesystemWatcher();
  const std::string path_str(path.ptr, path.length);
  auto status = envoy_watcher->addWatch(
      path_str, events,
      [weak_config = config->weak_from_this(), path_str](uint32_t events) -> absl::Status {
        if (auto config_shared = weak_config.lock()) {
          if (config_shared->in_module_config_ != nullptr &&
              config_shared->on_bootstrap_extension_file_changed_ != nullptr) {
            config_shared->on_bootstrap_extension_file_changed_(
                config_shared->thisAsVoidPtr(), config_shared->in_module_config_,
                {path_str.data(), path_str.size()}, events);
          }
        }
        return absl::OkStatus();
      });
  if (status.ok()) {
    config->file_watchers_.push_back(std::move(envoy_watcher));
  }
  return status.ok();
}

// -------------------- Admin Handler Callbacks --------------------

void envoy_dynamic_module_callback_bootstrap_extension_admin_set_response(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer response_body) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  if (response_body.ptr != nullptr && response_body.length > 0) {
    config->admin_response_body_.assign(response_body.ptr, response_body.length);
  }
}

bool envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer path_prefix,
    envoy_dynamic_module_type_module_buffer help_text, bool removable, bool mutates_server_state) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  Envoy::OptRef<Envoy::Server::Admin> admin = config->admin();
  if (!admin.has_value()) {
    return false;
  }

  const std::string prefix_str(path_prefix.ptr, path_prefix.length);
  const std::string help_str(help_text.ptr, help_text.length);

  // The admin server outlives the bootstrap extensions, so the handler must not keep the config
  // alive.
  return admin->addHandler(
      prefix_str, help_str,
      [weak_config = config->weak_from_this()](
          Envoy::Http::ResponseHeaderMap& response_headers, Envoy::Buffer::Instance& response,
          Envoy::Server::AdminStream& admin_stream) -> Envoy::Http::Code {
        std::shared_ptr<DynamicModuleBootstrapExtensionConfig> config_shared = weak_config.lock();
        if (config_shared == nullptr) {
          return Envoy::Http::Code::NotFound;
        }
        const auto& request_headers = admin_stream.getRequestHeaders();
        const auto method_entry = request_headers.getMethodValue();
        const auto path_entry = request_headers.getPathValue();
        const std::string method_str(method_entry.data(), method_entry.size());
        const std::string path_str(path_entry.data(), path_entry.size());

        std::string body_str;
        const Envoy::Buffer::Instance* request_body = admin_stream.getRequestBody();
        if (request_body != nullptr && request_body->length() > 0) {
          body_str = request_body->toString();
        }

        envoy_dynamic_module_type_envoy_buffer method_buf{method_str.data(), method_str.size()};
        envoy_dynamic_module_type_envoy_buffer path_buf{path_str.data(), path_str.size()};
        envoy_dynamic_module_type_envoy_buffer body_buf{body_str.data(), body_str.size()};

        // Clear any previous response body before calling the event hook.
        config_shared->admin_response_body_.clear();

        uint32_t status_code = config_shared->on_bootstrap_extension_admin_request_(
            config_shared->thisAsVoidPtr(), config_shared->in_module_config_, method_buf, path_buf,
            body_buf);

        if (!config_shared->admin_response_body_.empty()) {
          response.add(config_shared->admin_response_body_);
        }

        // Set content-type to text/plain by default.
        response_headers.setReferenceContentType(
            Envoy::Http::Headers::get().ContentTypeValues.Text);

        return static_cast<Envoy::Http::Code>(status_code);
      },
      removable, mutates_server_state);
}

bool envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer path_prefix) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  Envoy::OptRef<Envoy::Server::Admin> admin = config->admin();
  if (!admin.has_value()) {
    return false;
  }

  const std::string prefix_str(path_prefix.ptr, path_prefix.length);
  return admin->removeHandler(prefix_str);
}

bool envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer source_json) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  return config->subscribeEcds({name.ptr, name.length}, {source_json.ptr, source_json.length});
}

envoy_dynamic_module_type_bootstrap_config_snapshot_result
envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr,
    const envoy_dynamic_module_type_module_buffer* providers, size_t providers_count,
    envoy_dynamic_module_type_module_buffer name_regex,
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr* snapshot_out) {
  *snapshot_out = nullptr;
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  absl::InlinedVector<absl::string_view, 4> names;
  names.reserve(providers_count);
  for (size_t i = 0; i < providers_count; ++i) {
    names.emplace_back(providers[i].ptr, providers[i].length);
  }
  auto snapshot = config->getConfigSnapshot(
      names, name_regex.ptr != nullptr ? absl::string_view(name_regex.ptr, name_regex.length)
                                       : absl::string_view{});
  if (!snapshot.ok()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "dynamic modules: config snapshot collection failed: {}",
                        snapshot.status());
    switch (snapshot.status().code()) {
    case absl::StatusCode::kFailedPrecondition:
      return envoy_dynamic_module_type_bootstrap_config_snapshot_result_NotAllowed;
    case absl::StatusCode::kInvalidArgument:
      return envoy_dynamic_module_type_bootstrap_config_snapshot_result_InvalidRegex;
    case absl::StatusCode::kUnavailable:
      return envoy_dynamic_module_type_bootstrap_config_snapshot_result_Unavailable;
    default:
      return envoy_dynamic_module_type_bootstrap_config_snapshot_result_CollectionFailed;
    }
  }
  *snapshot_out = snapshot.value().release();
  return envoy_dynamic_module_type_bootstrap_config_snapshot_result_Success;
}

bool envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot,
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_json_fn json_fn,
    void* user_data) {
  auto json = static_cast<ConfigSnapshot*>(snapshot)->serialize();
  if (!json.ok()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "dynamic modules: config snapshot encoding failed: {}", json.status());
    return false;
  }
  json_fn({json->data(), json->size()}, user_data);
  return true;
}

void envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(
    envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr snapshot) {
  delete static_cast<ConfigSnapshot*>(snapshot);
}

// -------------------- Cluster Lifecycle Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableClusterLifecycle();
}

// -------------------- Listener Lifecycle Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableListenerLifecycle();
}

// -------------------- Secret Lifecycle Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableSecretLifecycle();
}

// -------------------- xDS Notification Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr config_envoy_ptr, bool enabled) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(config_envoy_ptr);
  return config->setXdsNotifications(enabled);
}

// -------------------- Runtime Update Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(
    envoy_dynamic_module_type_bootstrap_extension_envoy_ptr extension_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* extension = static_cast<DynamicModuleBootstrapExtension*>(extension_envoy_ptr);
  return extension->enableRuntimeUpdate(absl::string_view(key.ptr, key.length));
}

// -------------------- Run On All Workers Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    uint64_t event_id) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->runOnAllWorkers(event_id);
}

// -------------------- Cluster Writer Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableClusterWriter();
}

envoy_dynamic_module_type_bootstrap_cluster_writer_update_result
envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_buffer cluster,
    envoy_dynamic_module_type_module_buffer version_info, uint64_t* update_id_out) {
  *update_id_out = 0;
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleClusterWriter* cluster_writer = config->cluster_writer_.get();
  if (cluster_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_cluster_writer_update_result_NotAllowed;
  }
  return cluster_writer->addOrUpdateCluster(
      {cluster_name.ptr, cluster_name.length}, {cluster.ptr, cluster.length},
      {version_info.ptr, version_info.length}, *update_id_out);
}

envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result
envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer cluster_name) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleClusterWriter* cluster_writer = config->cluster_writer_.get();
  if (cluster_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result_NotAllowed;
  }
  return cluster_writer->removeCluster({cluster_name.ptr, cluster_name.length});
}

// -------------------- Listener Writer Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableListenerWriter();
}

envoy_dynamic_module_type_bootstrap_listener_writer_update_result
envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer listener_name,
    envoy_dynamic_module_type_module_buffer listener,
    envoy_dynamic_module_type_module_buffer version_info, uint64_t* update_id_out) {
  *update_id_out = 0;
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_listener_writer_update_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleListenerWriter* listener_writer = config->listener_writer_.get();
  if (listener_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_listener_writer_update_result_NotAllowed;
  }
  return listener_writer->addOrUpdateListener(
      {listener_name.ptr, listener_name.length}, {listener.ptr, listener.length},
      {version_info.ptr, version_info.length}, *update_id_out);
}

envoy_dynamic_module_type_bootstrap_listener_writer_removal_result
envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer listener_name) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_listener_writer_removal_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleListenerWriter* listener_writer = config->listener_writer_.get();
  if (listener_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_listener_writer_removal_result_NotAllowed;
  }
  return listener_writer->removeListener({listener_name.ptr, listener_name.length});
}

// -------------------- Filter Chain Config Writer Callbacks --------------------

bool envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  return config->enableFilterChainConfigWriter();
}

envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result
envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_chain_name,
    envoy_dynamic_module_type_module_buffer filter_chain, uint64_t* update_id_out) {
  *update_id_out = 0;
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleFilterChainConfigWriter* filter_chain_config_writer =
      config->filter_chain_config_writer_.get();
  if (filter_chain_config_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result_NotAllowed;
  }
  return filter_chain_config_writer->addOrUpdateFilterChain(
      {filter_chain_name.ptr, filter_chain_name.length}, {filter_chain.ptr, filter_chain.length},
      *update_id_out);
}

envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result
envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
    envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr extension_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_chain_name) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result_NotAllowed;
  }
  auto* config = static_cast<DynamicModuleBootstrapExtensionConfig*>(extension_config_envoy_ptr);
  DynamicModuleFilterChainConfigWriter* filter_chain_config_writer =
      config->filter_chain_config_writer_.get();
  if (filter_chain_config_writer == nullptr) {
    return envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result_NotAllowed;
  }
  return filter_chain_config_writer->removeFilterChain(
      {filter_chain_name.ptr, filter_chain_name.length});
}

} // extern "C"
