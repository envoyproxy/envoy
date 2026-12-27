#if !defined(__linux__)
#error "Linux platform file is part of non-Linux build."
#endif

#include "source/exe/platform_impl.h"

#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

#include "source/common/common/thread_impl.h"
#include "source/common/common/utility.h"
#include "source/common/filesystem/filesystem_impl.h"

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"

namespace Envoy {

namespace {

// Subset of <linux/landlock.h>, which is missing in the headers of older kernels. The system call
// numbers are the same on all architectures that Envoy supports.
constexpr long SysLandlockCreateRuleset = 444;
constexpr long SysLandlockRestrictSelf = 446;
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
  // A ruleset without rules denies everything that it handles, here only the execution of files.
  // Mapping shared libraries is not affected.
  const LandlockRulesetAttr attr{LandlockAccessFsExecute};
  const int ruleset = syscall(SysLandlockCreateRuleset, &attr, sizeof(attr), 0);
  if (ruleset == -1) {
    const int error = errno;
    const std::string message =
        absl::StrCat("cannot create a Landlock ruleset: ", errorDetails(error));
    // The kernel does not support Landlock, Landlock is disabled, or a sandbox (e.g. the one of a
    // container) blocks the system call.
    if (error == ENOSYS || error == EOPNOTSUPP || error == EPERM) {
      return absl::UnimplementedError(message);
    }
    return absl::InternalError(message);
  }
  absl::Cleanup close_ruleset = [ruleset] { ::close(ruleset); };

  // The kernel requires this before an unprivileged thread can restrict itself.
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == -1) {
    return absl::InternalError(absl::StrCat("cannot set no_new_privs: ", errorDetails(errno)));
  }
  if (syscall(SysLandlockRestrictSelf, ruleset, 0) == -1) {
    return absl::InternalError(
        absl::StrCat("cannot enforce the Landlock ruleset: ", errorDetails(errno)));
  }
  return absl::OkStatus();
}

} // namespace Envoy
