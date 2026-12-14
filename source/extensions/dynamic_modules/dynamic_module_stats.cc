#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include <algorithm>
#include <utility>

#include "envoy/singleton/manager.h"

#include "source/common/common/thread.h"
#include "source/common/stats/utility.h"
#include "source/extensions/dynamic_modules/module_registry.h"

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
  MemoryStatName(Stats::Scope& scope, absl::string_view leaf, absl::string_view module_name)
      : pool(scope.symbolTable()),
        elements{Stats::DynamicName(DynamicModulesStatRoot), Stats::DynamicName(MemoryStatPrefix),
                 Stats::DynamicName(leaf)},
        tags{{pool.add("module_name"), pool.add(Stats::Utility::sanitizeStatsName(module_name))}} {}

  Stats::StatNameDynamicPool pool;
  const Stats::ElementVec elements;
  const Stats::StatNameTagVector tags;
};

Stats::Gauge& allocatedBytesGauge(Stats::Scope& scope, absl::string_view module_name) {
  const MemoryStatName stat_name(scope, MemoryAllocatedBytesStat, module_name);
  // The memory belongs to the modules of this process, so a hot restart does not add the parent's.
  return Stats::Utility::gaugeFromElements(scope, stat_name.elements,
                                           Stats::Gauge::ImportMode::NeverImport, stat_name.tags);
}

Stats::Counter& refusedAllocationsCounter(Stats::Scope& scope, absl::string_view module_name) {
  const MemoryStatName stat_name(scope, MemoryRefusedAllocationsStat, module_name);
  return Stats::Utility::counterFromElements(scope, stat_name.elements, stat_name.tags);
}

Stats::Gauge& limitBytesGauge(Stats::Scope& scope, absl::string_view module_name) {
  const MemoryStatName stat_name(scope, MemoryLimitBytesStat, module_name);
  return Stats::Utility::gaugeFromElements(scope, stat_name.elements,
                                           Stats::Gauge::ImportMode::NeverImport, stat_name.tags);
}

// What the objects that share a name report together.
struct NameTotals {
  MemoryUsage usage{};
  uint64_t limit_bytes{};
  bool every_object_has_a_limit{true};
};

} // namespace

MemoryStatsReporter::MemoryStatsReporter(Event::Dispatcher& main_thread_dispatcher,
                                         Stats::Scope& scope, std::chrono::milliseconds interval)
    : scope_(scope), interval_(interval), timer_(main_thread_dispatcher.createTimer([this] {
        report();
        timer_->enableTimer(interval_);
      })) {
  timer_->enableTimer(interval_);
}

void MemoryStatsReporter::startIfNeeded(
    OptRef<Server::Configuration::CommonFactoryContext> context) {
  if (!context.has_value()) {
    return;
  }
  auto* server_context = dynamic_cast<Server::Configuration::ServerFactoryContext*>(&*context);
  if (server_context == nullptr) {
    return;
  }
  server_context->singletonManager().getTyped<MemoryStatsReporter>(
      SINGLETON_MANAGER_REGISTERED_NAME(dynamic_module_memory_stats_reporter),
      [server_context] {
        return std::make_shared<MemoryStatsReporter>(server_context->mainThreadDispatcher(),
                                                     server_context->serverScope(),
                                                     server_context->statsConfig().flushInterval());
      },
      /*pin=*/true);
}

void MemoryStatsReporter::report() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  absl::flat_hash_map<std::string, NameTotals> totals_by_name;
  absl::flat_hash_map<uint64_t, uint64_t> refused_allocations;
  for (const LoadedModule& module : loadedModules()) {
    const auto previous = refused_allocations_.find(module.id);
    if (!module.memory_usage.has_value()) {
      // Keeps the last count of a module that stops reporting for a while, so that its refusals
      // are not counted again when it reports again.
      if (previous != refused_allocations_.end()) {
        refused_allocations.emplace(module.id, previous->second);
      }
      continue;
    }
    const uint64_t refused = module.memory_usage->refused_allocations;
    const uint64_t previous_refused =
        previous == refused_allocations_.end() ? 0 : std::min(previous->second, refused);
    NameTotals& totals = totals_by_name[module.info.name];
    totals.usage.allocated_bytes += module.memory_usage->allocated_bytes;
    totals.usage.refused_allocations += refused - previous_refused;
    totals.limit_bytes += module.memory_limit_bytes;
    totals.every_object_has_a_limit =
        totals.every_object_has_a_limit && module.memory_limit_bytes > 0;
    refused_allocations.emplace(module.id, refused);
  }
  refused_allocations_ = std::move(refused_allocations);

  for (const std::string& name : reported_names_) {
    if (!totals_by_name.contains(name)) {
      allocatedBytesGauge(scope_, name).set(0);
      limitBytesGauge(scope_, name).set(0);
    }
  }
  reported_names_.clear();
  for (const auto& [name, totals] : totals_by_name) {
    refusedAllocationsCounter(scope_, name).add(totals.usage.refused_allocations);
    allocatedBytesGauge(scope_, name).set(totals.usage.allocated_bytes);
    limitBytesGauge(scope_, name).set(totals.every_object_has_a_limit ? totals.limit_bytes : 0);
    reported_names_.insert(name);
  }
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
