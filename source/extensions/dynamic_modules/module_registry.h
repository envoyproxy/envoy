#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "absl/strings/string_view.h"

struct envoy_dynamic_module_type_memory_usage;

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

/**
 * The memory that a module reports through envoy_dynamic_module_on_program_get_memory_usage.
 */
struct MemoryUsage {
  // The bytes that the module has reserved for its allocations, which its memory limit caps.
  uint64_t reserved_bytes{};
  // The allocations that the module refused under its memory limit since it was loaded.
  uint64_t refused_allocations{};
};

using OnProgramGetMemoryUsageType = bool (*)(envoy_dynamic_module_type_memory_usage*);

/**
 * A snapshot of one loaded object in the registry of loaded modules.
 */
struct LoadedModule {
  // The name that the load that registered the object while no other load held it gave it.
  std::string name;
  // What the module reported when the snapshot was taken, or nullopt if it reported nothing.
  std::optional<MemoryUsage> memory_usage;
};

/**
 * Records in the process-wide registry of loaded modules that one more DynamicModule holds the
 * loaded object. A registration while no other DynamicModule holds the object records its name and
 * memory usage hook. A registration while another DynamicModule holds the object only counts the
 * reference.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 * @param name the name to record for the object.
 * @param on_program_get_memory_usage the memory usage hook of the module, or nullptr.
 */
void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          absl::string_view name,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage);

/**
 * Records that one DynamicModule no longer holds the loaded object, and removes the object from
 * the registry when no DynamicModule holds it anymore. Can be called from any thread, and must be
 * called before the handle is closed.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 */
void unregisterLoadedModule(const void* handle, absl::string_view static_module_name);

/**
 * @return a snapshot of every object in the registry of loaded modules, with the memory usage that
 * each module reports now. The registry stays locked while the modules report, so that none of
 * them is unloaded meanwhile.
 */
std::vector<LoadedModule> loadedModules();

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
