#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include <algorithm>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "envoy/server/admin.h"
#include "envoy/singleton/manager.h"

#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/http/headers.h"
#include "source/common/json/json_streamer.h"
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

Stats::Counter& refusedAllocationsCounter(Stats::Scope& scope, absl::string_view stat_module_name) {
  const MemoryStatName stat_name(scope, MemoryRefusedAllocationsStat, stat_module_name);
  return Stats::Utility::counterFromElements(scope, stat_name.elements, stat_name.tags);
}

Stats::Gauge& limitBytesGauge(Stats::Scope& scope, absl::string_view stat_module_name) {
  const MemoryStatName stat_name(scope, MemoryLimitBytesStat, stat_module_name);
  return Stats::Utility::gaugeFromElements(scope, stat_name.elements,
                                           Stats::Gauge::ImportMode::NeverImport, stat_name.tags);
}

// The response is a documented interface, in docs/root/operations/admin.rst, so its field names and
// the order of its fields stay stable.
Http::Code handlerLoadedModules(Http::ResponseHeaderMap& response_headers,
                                Buffer::Instance& response, Server::AdminStream&) {
  std::vector<LoadedModule> modules = loadedModules();
  std::sort(modules.begin(), modules.end(), [](const LoadedModule& a, const LoadedModule& b) {
    return std::tie(a.description.name, a.description.path) <
           std::tie(b.description.name, b.description.path);
  });

  response_headers.setReferenceContentType(Http::Headers::get().ContentTypeValues.Json);
  Json::BufferStreamer streamer(response);
  Json::BufferStreamer::MapPtr root = streamer.makeRootMap();
  root->addKey("modules");
  Json::BufferStreamer::ArrayPtr entries = root->addArray();
  for (const LoadedModule& module : modules) {
    Json::BufferStreamer::MapPtr entry = entries->addMap();
    entry->addEntries({{"name", module.description.name},
                       {"path", module.description.path},
                       {"static", module.is_static},
                       {"references", static_cast<uint64_t>(module.references)},
                       {"abi_version", module.description.abi_version},
                       {"do_not_close", module.description.do_not_close},
                       {"load_globally", module.description.load_globally}});
    if (module.memory_usage.has_value() || module.memory_limit_bytes != 0) {
      entry->addKey("memory");
      Json::BufferStreamer::MapPtr memory = entry->addMap();
      if (module.memory_usage.has_value()) {
        memory->addEntries({{"reserved_bytes", module.memory_usage->reserved_bytes},
                            {"refused_allocations", module.memory_usage->refused_allocations}});
      }
      memory->addEntries({{"limit_bytes", module.memory_limit_bytes}});
    }
  }
  return Http::Code::OK;
}

// The handler must capture nothing, since the admin interface can outlive the reporter.
void registerLoadedModulesAdminHandler(OptRef<Server::Admin> admin) {
  if (!admin.has_value()) {
    return;
  }
  // A module can register an admin handler only as a bootstrap extension, whose load passes a
  // server context and so reaches this first, so only an extension that is not a dynamic module
  // can hold the path already.
  if (!admin->addHandler(std::string(LoadedModulesAdminPath), "list the loaded dynamic modules",
                         handlerLoadedModules, /*removable=*/false,
                         /*mutates_server_state=*/false)) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), warn,
                        "Did not register the {} admin endpoint, since its path is taken.",
                        LoadedModulesAdminPath);
  }
}

} // namespace

MemoryStatsReporter::MemoryStatsReporter(Event::Dispatcher& main_thread_dispatcher,
                                         Stats::Scope& scope, std::chrono::milliseconds interval)
    : scope_(scope), interval_(interval), timer_(main_thread_dispatcher.createTimer([this] {
        report();
        timer_->enableTimer(interval_);
      })) {
  timer_->enableTimer(interval_);
}

MemoryStatsReporter::~MemoryStatsReporter() {
  // A later server in this process must not count the refusals that this one did not report.
  takeModuleMemoryReports();
}

void MemoryStatsReporter::startIfNeeded(
    OptRef<Server::Configuration::ServerFactoryContext> context) {
  // The process sets its server context only on the main thread, so a load without a context on
  // a worker, such as the Hickory DNS resolver's, starts nothing. A load before the server sets it
  // starts nothing either, and the next load that has it starts the reporter, which then polls
  // every module loaded earlier.
  Server::Configuration::ServerFactoryContext* server_context =
      context.has_value() ? &*context
                          : Server::Configuration::ServerFactoryContextInstance::getExisting();
  if (server_context == nullptr) {
    return;
  }
  server_context->singletonManager().getTyped<MemoryStatsReporter>(
      SINGLETON_MANAGER_REGISTERED_NAME(dynamic_module_memory_stats_reporter),
      [server_context] {
        registerLoadedModulesAdminHandler(server_context->admin());
        return std::make_shared<MemoryStatsReporter>(
            server_context->mainThreadDispatcher(), server_context->serverScope(),
            std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(server_context->bootstrap(),
                                                                 stats_flush_interval, 5000)));
      },
      /*pin=*/true);
}

void MemoryStatsReporter::report() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  struct NameUsage {
    std::optional<uint64_t> reserved_bytes;
    uint64_t new_refused_allocations{};
    std::optional<uint64_t> memory_limit_bytes;
  };
  absl::flat_hash_map<std::string, NameUsage> usage_by_stat_name;
  for (const ModuleMemoryReport& module_report : takeModuleMemoryReports()) {
    NameUsage& usage = usage_by_stat_name[Stats::Utility::sanitizeStatsName(module_report.name)];
    if (module_report.reserved_bytes.has_value()) {
      usage.reserved_bytes = usage.reserved_bytes.value_or(0) + *module_report.reserved_bytes;
    }
    if (module_report.memory_limit_bytes.has_value()) {
      usage.memory_limit_bytes =
          usage.memory_limit_bytes.has_value()
              ? combineMemoryLimits(*usage.memory_limit_bytes, *module_report.memory_limit_bytes)
              : *module_report.memory_limit_bytes;
    }
    usage.new_refused_allocations += module_report.new_refused_allocations;
  }

  absl::flat_hash_set<std::string> reported_names;
  absl::flat_hash_set<std::string> limited_names;
  for (const auto& [stat_name, usage] : usage_by_stat_name) {
    if (usage.reserved_bytes.has_value() || usage.new_refused_allocations > 0) {
      refusedAllocationsCounter(scope_, stat_name).add(usage.new_refused_allocations);
    }
    if (usage.reserved_bytes.has_value()) {
      reservedBytesGauge(scope_, stat_name).set(*usage.reserved_bytes);
      reported_names.insert(stat_name);
    }
    if (usage.memory_limit_bytes.has_value()) {
      limitBytesGauge(scope_, stat_name).set(*usage.memory_limit_bytes);
      limited_names.insert(stat_name);
    }
  }
  for (const std::string& stat_name : reported_names_) {
    if (!reported_names.contains(stat_name)) {
      reservedBytesGauge(scope_, stat_name).set(0);
    }
  }
  for (const std::string& stat_name : limited_names_) {
    if (!limited_names.contains(stat_name)) {
      limitBytesGauge(scope_, stat_name).set(0);
    }
  }
  reported_names_ = std::move(reported_names);
  limited_names_ = std::move(limited_names);
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
