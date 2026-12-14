#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

OnProgramGetMemoryUsageType DynamicModule::resolveOnProgramGetMemoryUsage() const {
  return getFunctionPointer<decltype(&envoy_dynamic_module_on_program_get_memory_usage)>(
             "envoy_dynamic_module_on_program_get_memory_usage")
      .value_or(nullptr);
}

void DynamicModule::registerLoaded(absl::string_view name) {
  if (registered_) {
    return;
  }
  registerLoadedModule(handle_, static_module_name_, name, on_program_get_memory_usage_);
  registered_ = true;
}

void DynamicModule::unregisterLoaded() {
  if (registered_) {
    unregisterLoadedModule(handle_, static_module_name_);
  }
}

absl::Status DynamicModule::setMemoryLimit(uint64_t limit_bytes) {
  // The loader registers a module only once its program init succeeded.
  if (!registered_) {
    return absl::FailedPreconditionError(
        absl::StrCat("Failed to set the memory limit of ", limit_bytes,
                     " bytes: the program init of the dynamic module did not succeed"));
  }
  const auto on_program_set_memory_limit =
      getFunctionPointer<decltype(&envoy_dynamic_module_on_program_set_memory_limit)>(
          "envoy_dynamic_module_on_program_set_memory_limit");
  if (!on_program_set_memory_limit.ok()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Failed to set the memory limit of ", limit_bytes,
        " bytes: the dynamic module does not export "
        "envoy_dynamic_module_on_program_set_memory_limit, so it does not support memory limits"));
  }
  if (!setLoadedModuleMemoryLimit(handle_, static_module_name_, *on_program_set_memory_limit,
                                  limit_bytes)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to set the memory limit of ", limit_bytes,
                     " bytes: the dynamic module does not support memory limits or rejected it"));
  }
  return absl::OkStatus();
}

std::optional<MemoryUsage> DynamicModule::memoryUsage() const {
  // The loader registers a module only once its program init succeeded.
  if (!registered_) {
    return std::nullopt;
  }
  return callOnProgramGetMemoryUsage(on_program_get_memory_usage_);
}

absl::Status applyConfiguredMemoryLimit(const ProtoDynamicModuleConfig& config,
                                        DynamicModule& module,
                                        OptRef<Server::Configuration::CommonFactoryContext> context,
                                        absl::string_view stat_name) {
  if (!config.has_memory_limit_bytes()) {
    return absl::OkStatus();
  }
  absl::Status status = module.setMemoryLimit(config.memory_limit_bytes().value());
  if (!status.ok()) {
    incrementLoadFailure(context, stat_name, MemoryLimitErrorStat);
  }
  return status;
}

std::string moduleNameFromPath(const std::filesystem::path& object_file_path) {
  const std::string stem = object_file_path.stem().string();
  return std::string(absl::StripPrefix(stem, "lib"));
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
