#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include <utility>

#include "source/common/common/assert.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

OnProgramGetMemoryUsageType DynamicModule::resolveOnProgramGetMemoryUsage() const {
  return getFunctionPointer<decltype(&envoy_dynamic_module_on_program_get_memory_usage)>(
             "envoy_dynamic_module_on_program_get_memory_usage")
      .value_or(nullptr);
}

void DynamicModule::registerLoaded(LoadedModuleInfo info) {
  ASSERT(!registered_);
  registerLoadedModule(handle_, static_module_name_, std::move(info), on_program_get_memory_usage_);
  registered_ = true;
}

void DynamicModule::unregisterLoaded() {
  if (registered_) {
    unregisterLoadedModule(handle_, static_module_name_);
  }
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
