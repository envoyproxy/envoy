#if !defined(__linux__)
#error "Linux platform file is part of non-Linux build."
#endif

#include "source/exe/platform_impl.h"

#include <sys/prctl.h>

#include <cerrno>
#include <cstdint>

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/api/os_sys_calls_impl_linux.h"
#include "source/common/common/thread_impl.h"
#include "source/common/common/utility.h"
#include "source/common/filesystem/filesystem_impl.h"

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"

namespace Envoy {

namespace {

// Subset of <linux/landlock.h>, which is missing in the headers of older kernels.
constexpr uint64_t LandlockAccessFsExecute = 1ULL << 0;

struct LandlockRulesetAttr {
  uint64_t handled_access_fs;
};

} // namespace

PlatformImpl::PlatformImpl()
    : thread_factory_(Thread::PosixThreadFactory::create()),
      file_system_(std::make_unique<Filesystem::InstanceImplPosix>()) {}

PlatformImpl::~PlatformImpl() = default;

bool PlatformImpl::enableCoreDump() { return prctl(PR_SET_DUMPABLE, 1) != -1; }

absl::Status PlatformImpl::denyExec() {
  Api::LinuxOsSysCalls& linux_os_sys_calls = Api::LinuxOsSysCallsSingleton::get();
  // A ruleset without rules denies everything that it handles, here only the execution of files.
  // Mapping shared libraries is not affected.
  const LandlockRulesetAttr attr{LandlockAccessFsExecute};
  const Api::SysCallIntResult ruleset =
      linux_os_sys_calls.landlock_create_ruleset(&attr, sizeof(attr), 0);
  if (ruleset.return_value_ == -1) {
    const std::string message =
        absl::StrCat("cannot create a Landlock ruleset: ", errorDetails(ruleset.errno_));
    // The kernel does not support Landlock, Landlock is disabled, or a sandbox (e.g. the one of a
    // container) blocks the system call.
    if (ruleset.errno_ == ENOSYS || ruleset.errno_ == EOPNOTSUPP || ruleset.errno_ == EPERM) {
      return absl::UnimplementedError(message);
    }
    return absl::InternalError(message);
  }
  absl::Cleanup close_ruleset = [fd = ruleset.return_value_] {
    Api::OsSysCallsSingleton::get().close(fd);
  };

  // The kernel requires this before an unprivileged thread can restrict itself.
  Api::SysCallIntResult result = linux_os_sys_calls.prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  if (result.return_value_ == -1) {
    return absl::InternalError(
        absl::StrCat("cannot set no_new_privs: ", errorDetails(result.errno_)));
  }
  result = linux_os_sys_calls.landlock_restrict_self(ruleset.return_value_, 0);
  if (result.return_value_ == -1) {
    return absl::InternalError(
        absl::StrCat("cannot enforce the Landlock ruleset: ", errorDetails(result.errno_)));
  }
  return absl::OkStatus();
}

} // namespace Envoy
