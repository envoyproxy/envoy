#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include <utility>

#include "envoy/singleton/manager.h"

#include "source/common/common/thread.h"
#include "source/common/protobuf/utility.h"
#include "source/common/stats/utility.h"
#include "source/extensions/dynamic_modules/module_registry.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

void incrementLoadFailure(OptRef<Server::Configuration::CommonFactoryContext> context,
                          absl::string_view config_name, absl::string_view leaf) {

  if (!context.has_value()) {
    return;
  }

  const std::string name =
      Stats::Utility::sanitizeStatsName(config_name.empty() ? "default" : config_name);
  Stats::StatNameDynamicPool pool(context->scope().symbolTable());
  Stats::StatNameTagVector tags{{pool.add("config_name"), pool.add(name)}};
  Stats::Utility::counterFromElements(
      context->scope(), {Stats::DynamicName(DynamicModulesStatRoot), Stats::DynamicName(leaf)},
      tags)
      .inc();
}

SINGLETON_MANAGER_REGISTRATION(dynamic_module_memory_stats_reporter);

namespace {

// The ``dynamic_modules.memory.<leaf>`` name and the ``module_name`` tag of a module's memory
// statistic. The pool must outlive the use of the tags.
struct MemoryStatName {
  MemoryStatName(Stats::Scope& scope, absl::string_view leaf, absl::string_view stat_module_name)
      : pool(scope.symbolTable()),
        elements{Stats::DynamicName(DynamicModulesStatRoot), Stats::DynamicName(MemoryStatPrefix),
                 Stats::DynamicName(leaf)},
        tags{{pool.add("module_name"), pool.add(stat_module_name)}} {}

  Stats::StatNameDynamicPool pool;
  const Stats::ElementVec elements;
  const Stats::StatNameTagVector tags;
};

Stats::Gauge& reservedBytesGauge(Stats::Scope& scope, absl::string_view stat_module_name) {
  const MemoryStatName stat_name(scope, MemoryReservedBytesStat, stat_module_name);
  // The memory belongs to the modules of this process, so a hot restart does not add the parent's.
  return Stats::Utility::gaugeFromElements(scope, stat_name.elements,
                                           Stats::Gauge::ImportMode::NeverImport, stat_name.tags);
}

Stats::Gauge& refusedAllocationsGauge(Stats::Scope& scope, absl::string_view stat_module_name) {
  const MemoryStatName stat_name(scope, MemoryRefusedAllocationsStat, stat_module_name);
  return Stats::Utility::gaugeFromElements(scope, stat_name.elements,
                                           Stats::Gauge::ImportMode::NeverImport, stat_name.tags);
}

} // namespace

MemoryStatsReporter::MemoryStatsReporter(Event::Dispatcher& main_thread_dispatcher,
                                         Stats::Scope& scope, std::chrono::milliseconds interval)
    : scope_(scope.createScope("", /*evictable=*/true)), interval_(interval),
      timer_(main_thread_dispatcher.createTimer([this] {
        report();
        timer_->enableTimer(interval_);
      })) {
  timer_->enableTimer(interval_);
}

void MemoryStatsReporter::startIfNeeded(
    OptRef<Server::Configuration::CommonFactoryContext> context) {
  // The process sets its server context only on the main thread, so a load without a context on
  // a worker, such as the Hickory DNS resolver of a UDP DNS filter, starts nothing. A load before
  // the server sets it starts nothing either, and the next load that has it starts the reporter,
  // which then polls every module loaded earlier.
  Server::Configuration::CommonFactoryContext* common_context =
      context.has_value() ? &*context
                          : Server::Configuration::ServerFactoryContextInstance::getExisting();
  if (common_context == nullptr) {
    return;
  }
  // The singleton manager is main thread only. A load that has a context runs on the main thread.
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  common_context->singletonManager().getTyped<MemoryStatsReporter>(
      SINGLETON_MANAGER_REGISTERED_NAME(dynamic_module_memory_stats_reporter),
      [common_context] {
        return std::make_shared<MemoryStatsReporter>(
            common_context->mainThreadDispatcher(), common_context->serverScope(),
            std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(common_context->api().bootstrap(),
                                                                 stats_flush_interval, 5000)));
      },
      /*pin=*/true);
}

void MemoryStatsReporter::report() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  absl::flat_hash_map<std::string, MemoryUsage> usage_by_stat_name;
  for (const LoadedModule& module : loadedModules()) {
    if (!module.memory_usage.has_value()) {
      continue;
    }
    MemoryUsage& usage = usage_by_stat_name[Stats::Utility::sanitizeStatsName(module.name)];
    usage.reserved_bytes += module.memory_usage->reserved_bytes;
    usage.refused_allocations += module.memory_usage->refused_allocations;
  }

  absl::flat_hash_set<std::string> reported_names;
  for (const auto& [stat_name, usage] : usage_by_stat_name) {
    reservedBytesGauge(*scope_, stat_name).set(usage.reserved_bytes);
    refusedAllocationsGauge(*scope_, stat_name).set(usage.refused_allocations);
    reported_names.insert(stat_name);
  }
  // A name whose objects all stopped reporting goes back to 0, which lets its gauges be evicted.
  for (const std::string& stat_name : reported_names_) {
    if (!reported_names.contains(stat_name)) {
      reservedBytesGauge(*scope_, stat_name).set(0);
      refusedAllocationsGauge(*scope_, stat_name).set(0);
    }
  }
  reported_names_ = std::move(reported_names);
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
