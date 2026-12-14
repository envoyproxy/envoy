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
  uint64_t reserved_bytes;
  // The allocations that the module refused under its memory limit since it was loaded.
  uint64_t refused_allocations;
};

using OnProgramGetMemoryUsageType = bool (*)(envoy_dynamic_module_type_memory_usage*);
using OnProgramSetMemoryLimitType = bool (*)(uint64_t);

/**
 * What the registry of loaded modules records of a loaded object on its first registration.
 */
struct LoadedModuleDescription {
  // The configured name of the module, else moduleNameFromPath() of its file.
  std::string name;
  // The path that the loader opened the object from, empty for a statically linked module.
  std::string path;
  // The ABI version that the envoy_dynamic_module_on_program_init of the module returned.
  std::string abi_version;
  // The do_not_close and load_globally of the load that opened the object, false for a statically
  // linked module.
  bool do_not_close;
  bool load_globally;
};

/**
 * A snapshot of one loaded object in the registry of loaded modules.
 */
struct LoadedModule {
  LoadedModuleDescription description;
  // Whether the module is statically linked into the Envoy binary.
  bool is_static;
  // The number of DynamicModule objects that hold the object.
  uint32_t references;
  // What the module reported when the snapshot was taken.
  std::optional<MemoryUsage> memory_usage;
  // The last memory limit that the module accepted, or 0 if it has none.
  uint64_t memory_limit_bytes;
};

/**
 * The memory of the loaded modules of one name, as the memory statistics read it.
 */
struct ModuleMemoryReport {
  std::string name;
  // The sum of the reserved bytes of the loaded objects of this name that report their memory, or
  // nullopt if none of them does.
  std::optional<uint64_t> reserved_bytes;
  // The allocations that the objects of this name refused since the previous call to
  // takeModuleMemoryReports(), including those of objects released meanwhile.
  uint64_t new_refused_allocations;
  // The memory limits of the objects of this name that report their memory, combined with
  // combineMemoryLimits().
  uint64_t memory_limit_bytes;
};

/**
 * @return the memory limit of two groups of loaded objects together, which is the sum of their
 * limits, or 0 if either of them has no limit.
 */
inline uint64_t combineMemoryLimits(uint64_t first, uint64_t second) {
  return first == 0 || second == 0 ? 0 : first + second;
}

/**
 * Records in the process-wide registry of loaded modules that one more DynamicModule holds the
 * loaded object. The first registration of an object records its description and memory usage
 * hook, and reads the hook once so that only the refusals after it count as new. A later
 * registration only counts the reference.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 * @param description what to record for the object.
 * @param on_program_get_memory_usage the memory usage hook of the module, or nullptr.
 */
void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          LoadedModuleDescription description,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage);

/**
 * Records that one DynamicModule no longer holds the loaded object. When no DynamicModule holds it
 * anymore, reads its hook one last time, keeps its new refusals for the next
 * takeModuleMemoryReports() and removes the object from the registry. Can be called from any
 * thread, and must be called before the handle is closed.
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
 * them is unloaded meanwhile. It counts no refusal, so it does not change what
 * takeModuleMemoryReports() returns.
 */
std::vector<LoadedModule> loadedModules();

/**
 * @return the memory of the loaded modules, one report per name that has memory or new refusals to
 * report. Each call counts a refusal once, so a process has one caller.
 */
std::vector<ModuleMemoryReport> takeModuleMemoryReports();

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
