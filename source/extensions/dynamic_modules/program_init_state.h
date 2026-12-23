#pragma once

#include <optional>
#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

/**
 * What the loader recorded of a shared object whose envoy_dynamic_module_on_program_init succeeded.
 */
struct InitializedSharedObject {
  // The ABI version that envoy_dynamic_module_on_program_init returned.
  std::string abi_version;
  // The do_not_close and load_globally of the load that opened the shared object.
  bool do_not_close;
  bool load_globally;
};

/**
 * @return what the loader recorded of the shared object if its envoy_dynamic_module_on_program_init
 * succeeded, or nullopt otherwise, so that a load that finds the shared object already loaded runs
 * it again only if it failed.
 * @param handle the handle of the shared object.
 */
std::optional<InitializedSharedObject> initializedSharedObject(const void* handle);

/**
 * Records that the loader opened a shared object, whose envoy_dynamic_module_on_program_init has
 * not succeeded yet, since a shared object that was unloaded can leave its handle to another one.
 * @param handle the handle of the shared object.
 * @param do_not_close the do_not_close of the load that opened it.
 * @param load_globally the load_globally of the load that opened it.
 */
void recordSharedObjectOpened(const void* handle, bool do_not_close, bool load_globally);

/**
 * Records that the envoy_dynamic_module_on_program_init of the loaded shared object succeeded.
 * @param handle the handle of the shared object.
 * @param abi_version the ABI version that the init function returned.
 * @return what the loader recorded of the shared object.
 */
InitializedSharedObject recordProgramInitSucceeded(const void* handle,
                                                   absl::string_view abi_version);

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
