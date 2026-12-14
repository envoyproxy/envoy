#include "source/extensions/dynamic_modules/program_init_state.h"

#include "source/common/common/macros.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

namespace {

struct OpenedSharedObject {
  bool do_not_close{};
  bool load_globally{};
  // Set once envoy_dynamic_module_on_program_init succeeds.
  std::optional<std::string> abi_version;
};

struct ProgramInitState {
  absl::Mutex mutex;
  absl::flat_hash_map<const void*, OpenedSharedObject> opened ABSL_GUARDED_BY(mutex);
};

ProgramInitState& programInitState() { MUTABLE_CONSTRUCT_ON_FIRST_USE(ProgramInitState); }

} // namespace

std::optional<InitializedSharedObject> initializedSharedObject(const void* handle) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  const auto it = state.opened.find(handle);
  if (it == state.opened.end() || !it->second.abi_version.has_value()) {
    return std::nullopt;
  }
  return InitializedSharedObject{*it->second.abi_version, it->second.do_not_close,
                                 it->second.load_globally};
}

void recordSharedObjectOpened(const void* handle, bool do_not_close, bool load_globally) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  state.opened.insert_or_assign(handle, OpenedSharedObject{do_not_close, load_globally, {}});
}

InitializedSharedObject recordProgramInitSucceeded(const void* handle,
                                                   absl::string_view abi_version) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  // A shared object that another component opened has no record yet, and none of the open flags.
  OpenedSharedObject& opened = state.opened[handle];
  opened.abi_version = std::string(abi_version);
  return InitializedSharedObject{*opened.abi_version, opened.do_not_close, opened.load_globally};
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
