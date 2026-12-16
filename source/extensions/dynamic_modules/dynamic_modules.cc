#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "absl/strings/strip.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

OnProgramGetMemoryUsageType DynamicModule::resolveOnProgramGetMemoryUsage() const {
  return getFunctionPointer<decltype(&envoy_dynamic_module_on_program_get_memory_usage)>(
             "envoy_dynamic_module_on_program_get_memory_usage")
      .value_or(nullptr);
}

void DynamicModule::registerLoaded(absl::string_view name, bool first_registration) {
  if (registered_) {
    return;
  }
  registerLoadedModule(handle_, static_module_name_, name, on_program_get_memory_usage_,
                       first_registration);
  registered_ = true;
}

void DynamicModule::unregisterLoaded() {
  if (registered_) {
    unregisterLoadedModule(handle_, static_module_name_);
  }
}

std::string moduleNameFromPath(const std::filesystem::path& object_file_path) {
  const std::string stem = object_file_path.stem().string();
  const absl::string_view name = absl::StripPrefix(stem, "lib");
  return name.empty() ? object_file_path.filename().string() : std::string(name);
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
