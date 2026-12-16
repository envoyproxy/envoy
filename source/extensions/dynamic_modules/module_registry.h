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

/**
 * A snapshot of one loaded object in the registry of loaded modules.
 */
struct LoadedModule {
  // The name that the load that registered the object while no other load held it gave it.
  std::string name;
  // The number of DynamicModule objects that hold the object.
  uint32_t references;
  // What the module reported when the snapshot was taken.
  std::optional<MemoryUsage> memory_usage;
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
  uint64_t new_refused_allocations{};
};

/**
 * Records in the process-wide registry of loaded modules that one more DynamicModule holds the
 * loaded object. A registration while no other DynamicModule holds the object records its name and
 * memory usage hook. Every refusal that the module reports counts when the loader knows that no
 * earlier load counted its refusals. A static module, and an object that stayed loaded since an
 * earlier registration, count only the refusals after their first report from now on, so that
 * refusals that an earlier load counted do not count again. A registration while another
 * DynamicModule holds the object only counts the reference.
 * @param handle the handle of the loaded object, nullptr for a statically linked module.
 * @param static_module_name the name of a statically linked module, empty otherwise.
 * @param name the name to record for the object.
 * @param on_program_get_memory_usage the memory usage hook of the module, or nullptr.
 * @param newly_loaded whether the loader knows that no earlier load counted the refusals of the
 * object, which it knows only when this load ran the program init of a shared object successfully
 * for the first time.
 */
void registerLoadedModule(const void* handle, absl::string_view static_module_name,
                          absl::string_view name,
                          OnProgramGetMemoryUsageType on_program_get_memory_usage,
                          bool newly_loaded);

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
 * @return a snapshot of every object in the registry of loaded modules, with the memory usage that
 * each module reports now. The registry stays locked while the modules report, so that none of
 * them is unloaded meanwhile.
 */
std::vector<LoadedModule> loadedModules();

/**
 * @return the memory of the loaded modules, one report per name that has memory or new refusals to
 * report. Each call counts a refusal once, so it has one consumer per process, the
 * MemoryStatsReporter of the server, which also calls it when it is destroyed to drop the refusals
 * that it did not report.
 */
std::vector<ModuleMemoryReport> takeModuleMemoryReports();

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
