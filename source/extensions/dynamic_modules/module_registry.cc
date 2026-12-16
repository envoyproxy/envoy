#include "source/extensions/dynamic_modules/module_registry.h"

#include <string>
#include <utility>

#include "source/common/common/assert.h"
#include "source/common/common/macros.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

namespace {

struct RegisteredModule {
  std::string name;
  uint32_t references;
  OnProgramGetMemoryUsageType on_program_get_memory_usage;
  // The refusals that the module reported when they were last counted, or nullopt until the module
  // first reports, whose count then becomes the baseline.
  std::optional<uint64_t> counted_refused_allocations;
};

// Loads and releases can run on any thread, since the last holder of a module can release it on
// any thread and the Hickory DNS resolver of a UDP DNS filter loads a static module on a worker.
struct ModuleRegistry {
  absl::Mutex mutex;
  absl::flat_hash_map<std::pair<const void*, std::string>, RegisteredModule>
      modules ABSL_GUARDED_BY(mutex);
  // The refusals of the objects released since the last report, by name.
  absl::flat_hash_map<std::string, uint64_t> released_refused_allocations ABSL_GUARDED_BY(mutex);
};

ModuleRegistry& moduleRegistry() { MUTABLE_CONSTRUCT_ON_FIRST_USE(ModuleRegistry); }

std::optional<MemoryUsage>
callOnProgramGetMemoryUsage(OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  if (on_program_get_memory_usage == nullptr) {
    return std::nullopt;
  }
  envoy_dynamic_module_type_memory_usage usage{};
  if (!on_program_get_memory_usage(&usage)) {
    return std::nullopt;
  }
  return MemoryUsage{usage.reserved_bytes, usage.refused_allocations};
}

// Returns the refusals that the module reported since they were last counted, and counts them.
uint64_t takeNewRefusedAllocations(RegisteredModule& module, const MemoryUsage& usage) {
  const std::optional<uint64_t> counted = module.counted_refused_allocations;
  module.counted_refused_allocations = usage.refused_allocations;
  return counted.has_value() && usage.refused_allocations > *counted
             ? usage.refused_allocations - *counted
             : 0;
}

} // namespace

void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          absl::string_view name,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage,
                          bool first_registration) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto [it, inserted] =
      registry.modules.try_emplace(std::make_pair(handle, std::string(static_module_name)));
  if (inserted) {
    // Only the refusals after this registration count, so that a module that stayed loaded since
    // an earlier registration does not count again the refusals counted then. A module that
    // reports nothing now has refused nothing that was counted if no earlier load registered it,
    // and otherwise its first report is the baseline.
    const std::optional<MemoryUsage> usage =
        callOnProgramGetMemoryUsage(on_program_get_memory_usage);
    std::optional<uint64_t> counted_refused_allocations;
    if (usage.has_value()) {
      counted_refused_allocations = usage->refused_allocations;
    } else if (first_registration) {
      counted_refused_allocations = 0;
    }
    it->second = RegisteredModule{std::string(name), 0, on_program_get_memory_usage,
                                  counted_refused_allocations};
  }
  ++it->second.references;
}

void unregisterLoadedModule(const void* handle, absl::string_view static_module_name) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto it = registry.modules.find(std::make_pair(handle, std::string(static_module_name)));
  ASSERT(it != registry.modules.end());
  if (it == registry.modules.end() || --it->second.references != 0) {
    return;
  }
  RegisteredModule& module = it->second;
  const std::optional<MemoryUsage> usage =
      callOnProgramGetMemoryUsage(module.on_program_get_memory_usage);
  if (usage.has_value()) {
    const uint64_t refused = takeNewRefusedAllocations(module, *usage);
    if (refused > 0) {
      registry.released_refused_allocations[module.name] += refused;
    }
  }
  registry.modules.erase(it);
}

std::vector<LoadedModule> loadedModules() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  std::vector<LoadedModule> modules;
  modules.reserve(registry.modules.size());
  for (const auto& [key, module] : registry.modules) {
    modules.push_back({module.name, module.references,
                       callOnProgramGetMemoryUsage(module.on_program_get_memory_usage)});
  }
  return modules;
}

// The reports count each refusal once, so the process has one consumer of them.
std::vector<ModuleMemoryReport> takeModuleMemoryReports() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  absl::flat_hash_map<std::string, ModuleMemoryReport> reports;
  for (auto& [key, module] : registry.modules) {
    const std::optional<MemoryUsage> usage =
        callOnProgramGetMemoryUsage(module.on_program_get_memory_usage);
    if (!usage.has_value()) {
      continue;
    }
    ModuleMemoryReport& report = reports[module.name];
    report.reserved_bytes = report.reserved_bytes.value_or(0) + usage->reserved_bytes;
    report.new_refused_allocations += takeNewRefusedAllocations(module, *usage);
  }
  for (const auto& [name, refused] : registry.released_refused_allocations) {
    reports[name].new_refused_allocations += refused;
  }
  registry.released_refused_allocations.clear();

  std::vector<ModuleMemoryReport> result;
  result.reserve(reports.size());
  for (auto& [name, report] : reports) {
    report.name = name;
    result.push_back(std::move(report));
  }
  return result;
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
