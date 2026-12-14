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

using ModuleKey = std::pair<const void*, std::string>;

// Loads and releases can run on any thread, since the last holder of a module can release it on
// any thread and the Hickory DNS resolver loads a static module on a worker.
struct ModuleRegistry {
  absl::Mutex mutex;
  absl::flat_hash_map<ModuleKey, RegisteredModule> modules ABSL_GUARDED_BY(mutex);
  // The refusals of the objects released since the last report, by name.
  absl::flat_hash_map<std::string, uint64_t> released_refused_allocations ABSL_GUARDED_BY(mutex);
  // The last memory limit that each loaded object accepted, kept while the object is not in
  // modules, since it can stay loaded.
  absl::flat_hash_map<ModuleKey, uint64_t> memory_limits ABSL_GUARDED_BY(mutex);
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

// Returns the last memory limit that the object accepted, or 0 if it has none.
uint64_t memoryLimitOf(const absl::flat_hash_map<ModuleKey, uint64_t>& memory_limits,
                       const ModuleKey& key) {
  const auto limit = memory_limits.find(key);
  return limit == memory_limits.end() ? 0 : limit->second;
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
                          OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto [it, inserted] =
      registry.modules.try_emplace(std::make_pair(handle, std::string(static_module_name)));
  if (inserted) {
    // A module that stayed loaded since an earlier registration keeps the refusals that were
    // counted then.
    const std::optional<MemoryUsage> usage =
        callOnProgramGetMemoryUsage(on_program_get_memory_usage);
    it->second = RegisteredModule{
        std::string(name), 0, on_program_get_memory_usage,
        usage.has_value() ? std::optional<uint64_t>(usage->refused_allocations) : std::nullopt};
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

bool setLoadedModuleMemoryLimit(const void* handle, absl::string_view static_module_name,
                                OnProgramSetMemoryLimitType on_program_set_memory_limit,
                                uint64_t limit_bytes) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  if (!on_program_set_memory_limit(limit_bytes)) {
    return false;
  }
  registry.memory_limits.insert_or_assign(std::make_pair(handle, std::string(static_module_name)),
                                          limit_bytes);
  return true;
}

void forgetLoadedModuleMemoryLimit(const void* handle) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  registry.memory_limits.erase(std::make_pair(handle, std::string()));
}

std::vector<LoadedModule> loadedModules() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  std::vector<LoadedModule> modules;
  modules.reserve(registry.modules.size());
  for (const auto& [key, module] : registry.modules) {
    modules.push_back({module.name, module.references,
                       callOnProgramGetMemoryUsage(module.on_program_get_memory_usage),
                       memoryLimitOf(registry.memory_limits, key)});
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
    const uint64_t limit = memoryLimitOf(registry.memory_limits, key);
    report.memory_limit_bytes = report.reserved_bytes.has_value()
                                    ? combineMemoryLimits(report.memory_limit_bytes, limit)
                                    : limit;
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
