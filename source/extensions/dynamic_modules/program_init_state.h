#pragma once

#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

/**
 * @return whether the envoy_dynamic_module_on_program_init of the loaded shared object succeeded,
 * so that a load that finds the shared object already loaded runs it again only if it failed.
 * @param handle the handle of the shared object.
 */
bool programInitSucceeded(const void* handle);

/**
 * @return the ABI version that the last successful envoy_dynamic_module_on_program_init of the
 * loaded shared object returned, or an empty string if it has not succeeded.
 * @param handle the handle of the shared object.
 */
std::string programInitAbiVersion(const void* handle);

/**
 * Records whether the envoy_dynamic_module_on_program_init of the loaded shared object succeeded. A
 * load that opens a shared object records that it has not succeeded yet, since a shared object
 * that was unloaded can leave its handle to another one.
 * @param handle the handle of the shared object.
 * @param succeeded whether the init function succeeded.
 * @param abi_version the ABI version that the init function returned when it succeeded.
 */
void setProgramInitSucceeded(const void* handle, bool succeeded,
                             absl::string_view abi_version = {});

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
