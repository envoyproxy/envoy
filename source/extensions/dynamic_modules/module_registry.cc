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
  uint64_t id;
  LoadedModuleInfo info;
  uint32_t references;
  OnProgramGetMemoryUsageType on_program_get_memory_usage;
};

using ModuleKey = std::pair<const void*, std::string>;

// Loads happen on the main thread, but the last holder of a module can release it on any thread.
struct ModuleRegistry {
  absl::Mutex mutex;
  uint64_t next_id ABSL_GUARDED_BY(mutex){1};
  absl::flat_hash_map<ModuleKey, RegisteredModule> modules ABSL_GUARDED_BY(mutex);
  // The last memory limit that each loaded object accepted, kept while the object is not in
  // modules, since it can stay loaded.
  absl::flat_hash_map<ModuleKey, uint64_t> memory_limits ABSL_GUARDED_BY(mutex);
};

ModuleRegistry& moduleRegistry() { MUTABLE_CONSTRUCT_ON_FIRST_USE(ModuleRegistry); }

} // namespace

std::optional<MemoryUsage>
callOnProgramGetMemoryUsage(OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  if (on_program_get_memory_usage == nullptr) {
    return std::nullopt;
  }
  envoy_dynamic_module_type_memory_usage usage{};
  if (!on_program_get_memory_usage(&usage)) {
    return std::nullopt;
  }
  return MemoryUsage{usage.allocated_bytes, usage.refused_allocations};
}

void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          LoadedModuleInfo info,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto [it, inserted] = registry.modules.try_emplace(
      std::make_pair(handle, std::string(static_module_name)),
      RegisteredModule{0, std::move(info), 0, on_program_get_memory_usage});
  if (inserted) {
    it->second.id = registry.next_id++;
  }
  ++it->second.references;
}

void unregisterLoadedModule(const void* handle, absl::string_view static_module_name) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto it = registry.modules.find(std::make_pair(handle, std::string(static_module_name)));
  ASSERT(it != registry.modules.end());
  if (it != registry.modules.end() && --it->second.references == 0) {
    registry.modules.erase(it);
  }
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
    const auto limit = registry.memory_limits.find(key);
    modules.push_back({module.id, module.info, module.references,
                       callOnProgramGetMemoryUsage(module.on_program_get_memory_usage),
                       limit == registry.memory_limits.end() ? 0 : limit->second});
  }
  return modules;
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
