#include "source/extensions/dynamic_modules/program_init_state.h"

#include "source/common/common/macros.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

namespace {

struct ProgramInitState {
  absl::Mutex mutex;
  // The ABI version that the init function of each shared object returned when it succeeded.
  absl::flat_hash_map<const void*, std::string> succeeded ABSL_GUARDED_BY(mutex);
};

ProgramInitState& programInitState() { MUTABLE_CONSTRUCT_ON_FIRST_USE(ProgramInitState); }

} // namespace

bool programInitSucceeded(const void* handle) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  return state.succeeded.contains(handle);
}

std::string programInitAbiVersion(const void* handle) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  auto it = state.succeeded.find(handle);
  return it == state.succeeded.end() ? std::string() : it->second;
}

void setProgramInitSucceeded(const void* handle, bool succeeded, absl::string_view abi_version) {
  ProgramInitState& state = programInitState();
  absl::MutexLock lock(state.mutex);
  if (succeeded) {
    state.succeeded.insert_or_assign(handle, std::string(abi_version));
  } else {
    state.succeeded.erase(handle);
  }
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
