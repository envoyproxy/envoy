#include "source/extensions/resource_monitors/dynamic_modules/config.h"

#include "envoy/registry/registry.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/resource_monitors/dynamic_modules/resource_monitor.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace DynamicModules {
namespace {

using DynamicModuleResourceMonitorProto =
    envoy::extensions::resource_monitors::dynamic_modules::v3::DynamicModuleResourceMonitor;

absl::StatusOr<Server::ResourceMonitorPtr>
createMemoryResourceMonitor(const DynamicModuleResourceMonitorProto& config) {
  if (!config.resource_monitor_name().empty() || config.has_resource_monitor_config()) {
    return absl::InvalidArgumentError(
        "resource_monitor_name and resource_monitor_config must not be set with memory_usage");
  }
  uint64_t max_heap_size_bytes = 0;
  if (config.memory_usage().has_max_heap_size_bytes()) {
    max_heap_size_bytes = config.memory_usage().max_heap_size_bytes().value();
  } else if (config.dynamic_module_config().has_memory_limit_bytes()) {
    // The monitor holds the module and with it the request for this limit, so the limit that the
    // module enforces is never looser.
    max_heap_size_bytes = config.dynamic_module_config().memory_limit_bytes().value();
  } else {
    return absl::InvalidArgumentError("memory_usage requires max_heap_size_bytes or the "
                                      "memory_limit_bytes of dynamic_module_config");
  }

  auto load_result =
      Extensions::DynamicModules::newDynamicModuleByConfig(config.dynamic_module_config(), {});
  RETURN_IF_NOT_OK_REF(load_result.status());
  return newDynamicModuleMemoryResourceMonitor(std::move(load_result->loaded), max_heap_size_bytes);
}

} // namespace

absl::StatusOr<Server::ResourceMonitorPtr>
DynamicModuleResourceMonitorFactory::createResourceMonitorFromProtoTyped(
    const envoy::extensions::resource_monitors::dynamic_modules::v3::DynamicModuleResourceMonitor&
        config,
    Server::Configuration::ResourceMonitorFactoryContext& context) {
  if (config.has_memory_usage()) {
    return createMemoryResourceMonitor(config);
  }
  if (config.resource_monitor_name().empty()) {
    return absl::InvalidArgumentError("resource_monitor_name is required without memory_usage");
  }

  // Resource monitors have no factory context, so only the synchronous local-file and by-name
  // module sources can succeed here. A remote source is rejected by the loader.
  auto load_result = Extensions::DynamicModules::newDynamicModuleByConfig(
      config.dynamic_module_config(), config.resource_monitor_name());
  RETURN_IF_NOT_OK_REF(load_result.status());

  std::string resource_monitor_config;
  if (config.has_resource_monitor_config()) {
    auto config_or_error = MessageUtil::knownAnyToBytes(config.resource_monitor_config());
    if (!config_or_error.ok()) {
      return absl::InvalidArgumentError(absl::StrCat("Failed to parse resource monitor config: ",
                                                     config_or_error.status().message()));
    }
    resource_monitor_config = std::move(config_or_error.value());
  }

  auto monitor_config = newDynamicModuleResourceMonitorConfig(
      config.resource_monitor_name(), resource_monitor_config, std::move(load_result->loaded),
      context.mainThreadDispatcher());
  RETURN_IF_NOT_OK_REF(monitor_config.status());
  if (monitor_config.value()->synchronous_feedback_enabled_) {
    return std::make_unique<DynamicModuleSynchronousFeedbackResourceMonitor>(
        std::move(monitor_config.value()));
  }
  return std::make_unique<DynamicModuleResourceMonitor>(std::move(monitor_config.value()));
}

/**
 * Static registration for the dynamic module resource monitor factory. @see RegistryFactory.
 */
REGISTER_FACTORY(DynamicModuleResourceMonitorFactory,
                 Server::Configuration::ResourceMonitorFactory);

} // namespace DynamicModules
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
