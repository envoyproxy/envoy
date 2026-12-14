#include "source/extensions/dynamic_modules/module_registry.h"

#include <set>
#include <string>
#include <utility>

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/common/macros.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

namespace {

struct RegisteredModule {
  LoadedModuleDescription description;
  uint32_t references;
  OnProgramGetMemoryUsageType on_program_get_memory_usage;
  // The refusals that the module reported when they were last counted, or nullopt until the module
  // first reports, whose count then becomes the baseline.
  std::optional<uint64_t> counted_refused_allocations;
  // The memory limit hook of the module, set with the first request.
  OnProgramSetMemoryLimitType on_program_set_memory_limit{};
  // The memory limits that the live holders of the object request.
  std::multiset<uint64_t> requested_memory_limits{};
  // The memory limit that Envoy applied to the module, or 0 if it applied none. It is never looser
  // than the strictest request.
  uint64_t applied_memory_limit_bytes{};
};

// A memory limit that a module refused to remove when its last holder released it.
struct RetainedMemoryLimit {
  uint64_t limit_bytes;
  OnProgramSetMemoryLimitType on_program_set_memory_limit;
};

using ModuleKey = std::pair<const void*, std::string>;

// Loads and releases can run on any thread, since the last holder of a module can release it on
// any thread and the Hickory DNS resolver loads a static module on a worker.
struct ModuleRegistry {
  absl::Mutex mutex;
  absl::flat_hash_map<ModuleKey, RegisteredModule> modules ABSL_GUARDED_BY(mutex);
  // The refusals of the objects released since the last report, by name.
  absl::flat_hash_map<std::string, uint64_t> released_refused_allocations ABSL_GUARDED_BY(mutex);
  // The limits that objects which are not in modules may still enforce, since they can stay
  // loaded, until the next registration of the object or forgetRetainedMemoryLimit().
  absl::flat_hash_map<ModuleKey, RetainedMemoryLimit> retained_memory_limits ABSL_GUARDED_BY(mutex);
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
                          LoadedModuleDescription description,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  const ModuleKey key(handle, std::string(static_module_name));
  auto [it, inserted] = registry.modules.try_emplace(key);
  if (inserted) {
    // A module that stayed loaded since an earlier registration keeps the refusals that were
    // counted then.
    const std::optional<MemoryUsage> usage =
        callOnProgramGetMemoryUsage(on_program_get_memory_usage);
    it->second = RegisteredModule{
        std::move(description), 0, on_program_get_memory_usage,
        usage.has_value() ? std::optional<uint64_t>(usage->refused_allocations) : std::nullopt};
    // It also keeps a limit that it refused to remove.
    if (auto retained = registry.retained_memory_limits.find(key);
        retained != registry.retained_memory_limits.end()) {
      it->second.applied_memory_limit_bytes = retained->second.limit_bytes;
      it->second.on_program_set_memory_limit = retained->second.on_program_set_memory_limit;
      registry.retained_memory_limits.erase(retained);
    }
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
      registry.released_refused_allocations[module.description.name] += refused;
    }
  }
  if (module.applied_memory_limit_bytes != 0) {
    registry.retained_memory_limits.insert_or_assign(
        it->first,
        RetainedMemoryLimit{module.applied_memory_limit_bytes, module.on_program_set_memory_limit});
  }
  registry.modules.erase(it);
}

void forgetRetainedMemoryLimit(const void* handle) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  registry.retained_memory_limits.erase(std::make_pair(handle, std::string()));
}

bool requestLoadedModuleMemoryLimit(const void* handle, absl::string_view static_module_name,
                                    OnProgramSetMemoryLimitType on_program_set_memory_limit,
                                    uint64_t limit_bytes) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto it = registry.modules.find(std::make_pair(handle, std::string(static_module_name)));
  ASSERT(it != registry.modules.end());
  if (it == registry.modules.end()) {
    return false;
  }
  RegisteredModule& module = it->second;
  if (module.applied_memory_limit_bytes == 0 || limit_bytes < module.applied_memory_limit_bytes) {
    if (!on_program_set_memory_limit(limit_bytes)) {
      return false;
    }
    module.applied_memory_limit_bytes = limit_bytes;
  }
  module.on_program_set_memory_limit = on_program_set_memory_limit;
  module.requested_memory_limits.insert(limit_bytes);
  return true;
}

void releaseLoadedModuleMemoryLimit(const void* handle, absl::string_view static_module_name,
                                    uint64_t limit_bytes) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto it = registry.modules.find(std::make_pair(handle, std::string(static_module_name)));
  ASSERT(it != registry.modules.end());
  if (it == registry.modules.end()) {
    return;
  }
  RegisteredModule& module = it->second;
  auto request = module.requested_memory_limits.find(limit_bytes);
  ASSERT(request != module.requested_memory_limits.end());
  if (request == module.requested_memory_limits.end()) {
    return;
  }
  module.requested_memory_limits.erase(request);
  // 0 removes the limit that Envoy applied.
  const uint64_t strictest =
      module.requested_memory_limits.empty() ? 0 : *module.requested_memory_limits.begin();
  if (module.applied_memory_limit_bytes == 0 || strictest == module.applied_memory_limit_bytes) {
    return;
  }
  if (module.on_program_set_memory_limit(strictest)) {
    module.applied_memory_limit_bytes = strictest;
    return;
  }
  if (strictest == 0) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), warn,
                        "Dynamic module {} refused to remove its memory limit of {} bytes",
                        module.description.name, module.applied_memory_limit_bytes);
  } else {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), warn,
                        "Dynamic module {} refused to raise its memory limit from {} to {} bytes",
                        module.description.name, module.applied_memory_limit_bytes, strictest);
  }
}

std::vector<LoadedModule> loadedModules() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  std::vector<LoadedModule> modules;
  modules.reserve(registry.modules.size());
  for (const auto& [key, module] : registry.modules) {
    modules.push_back({module.description, !key.second.empty(), module.references,
                       callOnProgramGetMemoryUsage(module.on_program_get_memory_usage),
                       module.applied_memory_limit_bytes});
  }
  return modules;
}

// The reports count each refusal once, so the process has one consumer of them.
std::vector<ModuleMemoryReport> takeModuleMemoryReports() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  absl::flat_hash_map<std::string, ModuleMemoryReport> reports;
  // The combined limit of every live object of each name, and the names with an object that reports
  // its memory or has a limit, whose reports carry it.
  absl::flat_hash_map<std::string, uint64_t> limit_by_name;
  absl::flat_hash_set<std::string> names_with_limit;
  for (auto& [key, module] : registry.modules) {
    const uint64_t limit = module.applied_memory_limit_bytes;
    if (auto [combined, first] = limit_by_name.try_emplace(module.description.name, limit);
        !first) {
      combined->second = combineMemoryLimits(combined->second, limit);
    }
    const std::optional<MemoryUsage> usage =
        callOnProgramGetMemoryUsage(module.on_program_get_memory_usage);
    if (usage.has_value() || limit != 0) {
      names_with_limit.insert(module.description.name);
    }
    if (!usage.has_value()) {
      continue;
    }
    ModuleMemoryReport& report = reports[module.description.name];
    report.reserved_bytes = report.reserved_bytes.value_or(0) + usage->reserved_bytes;
    report.new_refused_allocations += takeNewRefusedAllocations(module, *usage);
  }
  for (const std::string& name : names_with_limit) {
    reports[name].memory_limit_bytes = limit_by_name[name];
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
