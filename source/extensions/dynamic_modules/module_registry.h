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
  // The bytes that the module counts against its memory limit.
  uint64_t allocated_bytes;
  // The allocations that the module refused under its memory limit since it was loaded.
  uint64_t refused_allocations;
};

using OnProgramGetMemoryUsageType = bool (*)(envoy_dynamic_module_type_memory_usage*);
using OnProgramSetMemoryLimitType = bool (*)(uint64_t);

/**
 * Calls the envoy_dynamic_module_on_program_get_memory_usage of a module.
 * @param on_program_get_memory_usage the hook of the module, or nullptr if it does not export it.
 * @return the memory usage that the module reports, or nullopt if it does not export the hook or
 * the hook returns false.
 */
std::optional<MemoryUsage>
callOnProgramGetMemoryUsage(OnProgramGetMemoryUsageType on_program_get_memory_usage);

/**
 * What the registry of loaded modules records about a loaded object.
 */
struct LoadedModuleInfo {
  // The configured name of the module, else the path of its file.
  std::string name;
  // The path of the file of the module, empty for a statically linked module.
  std::string path;
  // The SHA-256 of a module that was fetched from a remote source, else empty.
  std::string sha256;
  // The ABI version that the envoy_dynamic_module_on_program_init of the module returned.
  std::string abi_version;
  bool do_not_close{};
  bool load_globally{};
};

/**
 * A snapshot of one loaded object in the registry of loaded modules.
 */
struct LoadedModule {
  // Identifies the object for as long as it stays in the registry. An object that leaves the
  // registry and is registered again gets a new id.
  uint64_t id;
  // What the first registration of the object recorded.
  LoadedModuleInfo info;
  // The number of DynamicModule objects that hold the object.
  uint32_t references;
  // What the module reported when the snapshot was taken.
  std::optional<MemoryUsage> memory_usage;
  // The last memory limit that the module accepted, or 0 if it has none.
  uint64_t memory_limit_bytes;
};

/**
 * Records in the process-wide registry of loaded modules that one more DynamicModule holds the
 * loaded object. The first registration of an object records its info and memory usage hook, and
 * a later one only counts the reference.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 * @param info what to record about the object.
 * @param on_program_get_memory_usage the memory usage hook of the module, or nullptr.
 */
void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          LoadedModuleInfo info,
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
 * Passes a memory limit to a loaded object through its
 * envoy_dynamic_module_on_program_set_memory_limit, and records the limit when the module accepts
 * it. The record outlives the registration of the object, since a module that stays loaded keeps
 * enforcing its limit, until forgetLoadedModuleMemoryLimit() is called for its handle. The registry
 * stays locked while the module runs the hook, so that the recorded limit is the one the module
 * accepted last.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 * @param on_program_set_memory_limit the memory limit hook of the module.
 * @param limit_bytes the memory limit in bytes.
 * @return whether the module accepted the limit.
 */
bool setLoadedModuleMemoryLimit(const void* handle, absl::string_view static_module_name,
                                OnProgramSetMemoryLimitType on_program_set_memory_limit,
                                uint64_t limit_bytes);

/**
 * Forgets the memory limit recorded for a handle. The loader calls it when it opens a shared
 * object that was not loaded, since a handle can be reused for another object after the object
 * that had it is unloaded.
 * @param handle the handle of the newly opened object.
 */
void forgetLoadedModuleMemoryLimit(const void* handle);

/**
 * @return a snapshot of every object in the registry of loaded modules, with the memory usage that
 * each module reports now. The registry stays locked while the modules report, so that none of
 * them is unloaded meanwhile.
 */
std::vector<LoadedModule> loadedModules();

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
