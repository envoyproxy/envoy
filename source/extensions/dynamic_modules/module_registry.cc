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
};

// Loads and releases can run on any thread, since the last holder of a module can release it on
// any thread and the Hickory DNS resolver of a UDP DNS filter loads a static module on a worker.
struct ModuleRegistry {
  absl::Mutex mutex;
  absl::flat_hash_map<std::pair<const void*, std::string>, RegisteredModule>
      modules ABSL_GUARDED_BY(mutex);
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

} // namespace

void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          absl::string_view name,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage) {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  auto [it, inserted] =
      registry.modules.try_emplace(std::make_pair(handle, std::string(static_module_name)));
  if (inserted) {
    it->second = RegisteredModule{std::string(name), 0, on_program_get_memory_usage};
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

std::vector<LoadedModule> loadedModules() {
  ModuleRegistry& registry = moduleRegistry();
  absl::MutexLock lock(registry.mutex);
  std::vector<LoadedModule> modules;
  modules.reserve(registry.modules.size());
  for (const auto& [key, module] : registry.modules) {
    modules.push_back(
        {module.name, callOnProgramGetMemoryUsage(module.on_program_get_memory_usage)});
  }
  return modules;
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
