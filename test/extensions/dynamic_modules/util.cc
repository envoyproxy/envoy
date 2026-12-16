#include "test/extensions/dynamic_modules/util.h"

#include "source/common/stats/utility.h"
#include "source/extensions/dynamic_modules/module_registry.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

uint64_t failureCounter(Stats::Scope& scope, absl::string_view leaf,
                        absl::string_view config_name) {
  Stats::StatNameDynamicPool pool(scope.symbolTable());
  Stats::StatNameTagVector tags{{pool.add("config_name"), pool.add(config_name)}};
  return Stats::Utility::counterFromElements(
             scope, {Stats::DynamicName("dynamic_modules"), Stats::DynamicName(leaf)}, tags)
      .value();
}

uint64_t memoryReservedBytes(Stats::Scope& scope, absl::string_view module_name) {
  Stats::StatNameDynamicPool pool(scope.symbolTable());
  Stats::StatNameTagVector tags{{pool.add("module_name"), pool.add(module_name)}};
  return Stats::Utility::gaugeFromElements(scope,
                                           {Stats::DynamicName("dynamic_modules"),
                                            Stats::DynamicName("memory"),
                                            Stats::DynamicName("reserved_bytes")},
                                           Stats::Gauge::ImportMode::NeverImport, tags)
      .value();
}

std::optional<uint64_t> appliedMemoryLimit(absl::string_view module_name) {
  for (const LoadedModule& module : loadedModules()) {
    if (module.name == module_name) {
      return module.memory_limit_bytes;
    }
  }
  return std::nullopt;
}

uint64_t memoryRefusedAllocations(Stats::Scope& scope, absl::string_view module_name) {
  Stats::StatNameDynamicPool pool(scope.symbolTable());
  Stats::StatNameTagVector tags{{pool.add("module_name"), pool.add(module_name)}};
  return Stats::Utility::counterFromElements(scope,
                                             {Stats::DynamicName("dynamic_modules"),
                                              Stats::DynamicName("memory"),
                                              Stats::DynamicName("refused_allocations")},
                                             tags)
      .value();
}

std::string testSharedObjectPath(std::string name, std::string language) {
  return TestEnvironment::substitute(
             "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/") +
         language + "/lib" + name + ".so";
}

void DynamicModulesTestEnvironment::setModulesSearchPath() {
  std::string path =
      TestEnvironment::substitute("{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c");
  TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH", path, 1);
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
