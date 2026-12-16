#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include "source/common/common/assert.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include "absl/status/status.h"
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

void DynamicModule::registerLoaded(absl::string_view name, bool newly_loaded) {
  if (registered_) {
    return;
  }
  registerLoadedModule(handle_, static_module_name_, name, on_program_get_memory_usage_,
                       newly_loaded);
  registered_ = true;
}

void DynamicModule::unregisterLoaded() {
  if (!registered_) {
    return;
  }
  if (requested_memory_limit_bytes_ != 0) {
    releaseLoadedModuleMemoryLimit(handle_, static_module_name_, requested_memory_limit_bytes_);
  }
  unregisterLoadedModule(handle_, static_module_name_);
}

absl::Status DynamicModule::setMemoryLimit(uint64_t limit_bytes) {
  // The loader registers a module only once its program init succeeded.
  if (!registered_) {
    return absl::FailedPreconditionError(
        absl::StrCat("Failed to set the memory limit of ", limit_bytes,
                     " bytes: the program init of the dynamic module did not succeed"));
  }
  if (requested_memory_limit_bytes_ != 0) {
    return absl::FailedPreconditionError(
        absl::StrCat("Failed to set the memory limit of ", limit_bytes,
                     " bytes: the holder already requests a memory limit of ",
                     requested_memory_limit_bytes_, " bytes"));
  }
  if (limit_bytes == 0 || limit_bytes > MaxMemoryLimitBytes) {
    return absl::InvalidArgumentError(absl::StrCat("Failed to set the memory limit of ",
                                                   limit_bytes, " bytes: it must be between 1 and ",
                                                   MaxMemoryLimitBytes, " bytes"));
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
  if (!requestLoadedModuleMemoryLimit(handle_, static_module_name_, *on_program_set_memory_limit,
                                      limit_bytes)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to set the memory limit of ", limit_bytes,
                     " bytes: the dynamic module does not support memory limits or rejected it"));
  }
  requested_memory_limit_bytes_ = limit_bytes;
  return absl::OkStatus();
}

absl::Status applyConfiguredMemoryLimit(const ProtoDynamicModuleConfig& config,
                                        DynamicModule& module,
                                        OptRef<Server::Configuration::CommonFactoryContext> context,
                                        absl::string_view stat_name,
                                        absl::string_view load_failure_stat) {
  if (!config.has_memory_limit_bytes()) {
    return absl::OkStatus();
  }
  absl::Status status = module.setMemoryLimit(config.memory_limit_bytes().value());
  if (status.ok()) {
    return status;
  }
  // A module whose program init failed is a load failure, not a limit that it refused.
  if (!absl::IsFailedPrecondition(status)) {
    incrementLoadFailure(context, stat_name, MemoryLimitErrorStat);
  } else if (!load_failure_stat.empty()) {
    incrementLoadFailure(context, stat_name, load_failure_stat);
  }
  return status;
}

ProtoDynamicModuleConfig configWithoutMemoryLimit(const ProtoDynamicModuleConfig& config) {
  ProtoDynamicModuleConfig copy = config;
  copy.clear_memory_limit_bytes();
  return copy;
}

std::string moduleNameFromPath(const std::filesystem::path& object_file_path) {
  const std::string stem = object_file_path.stem().string();
  const absl::string_view name = absl::StripPrefix(stem, "lib");
  return name.empty() ? object_file_path.filename().string() : std::string(name);
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
