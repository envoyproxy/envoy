#if !defined(__linux__)
#error "Linux platform file is part of non-Linux build."
#endif

#include "source/common/api/os_sys_calls_impl_linux.h"

#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>

// The headers of older kernels do not define these numbers. They are the same on all architectures,
// apart from the offset that MIPS adds for each ABI.
#ifndef __NR_landlock_create_ruleset
#ifdef __mips__
#define __NR_landlock_create_ruleset (__NR_Linux + 444)
#else
#define __NR_landlock_create_ruleset 444
#endif
#endif

#ifndef __NR_landlock_restrict_self
#ifdef __mips__
#define __NR_landlock_restrict_self (__NR_Linux + 446)
#else
#define __NR_landlock_restrict_self 446
#endif
#endif

namespace Envoy {
namespace Api {

SysCallIntResult LinuxOsSysCallsImpl::sched_getaffinity(pid_t pid, size_t cpusetsize,
                                                        cpu_set_t* mask) {
  const int rc = ::sched_getaffinity(pid, cpusetsize, mask);
  return {rc, errno};
}

SysCallIntResult LinuxOsSysCallsImpl::setns(int fd, int nstype) const {
  const int rc = ::setns(fd, nstype);
  return {rc, errno};
}

SysCallIntResult LinuxOsSysCallsImpl::prctl(int option, unsigned long arg2, unsigned long arg3,
                                            unsigned long arg4, unsigned long arg5) {
  const int rc = ::prctl(option, arg2, arg3, arg4, arg5);
  return {rc, errno};
}

SysCallIntResult LinuxOsSysCallsImpl::landlock_create_ruleset(const void* attr, size_t size,
                                                              uint32_t flags) {
  const int rc = ::syscall(__NR_landlock_create_ruleset, attr, size, flags);
  return {rc, errno};
}

SysCallIntResult LinuxOsSysCallsImpl::landlock_restrict_self(int ruleset_fd, uint32_t flags) {
  const int rc = ::syscall(__NR_landlock_restrict_self, ruleset_fd, flags);
  return {rc, errno};
}

} // namespace Api
} // namespace Envoy
