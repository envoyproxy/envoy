#pragma once

#if !defined(__linux__)
#error "Linux platform file is part of non-Linux build."
#endif

#include "envoy/api/os_sys_calls_linux.h"

#include "source/common/singleton/threadsafe_singleton.h"

namespace Envoy {
namespace Api {

class LinuxOsSysCallsImpl : public LinuxOsSysCalls {
public:
  // Api::LinuxOsSysCalls
  SysCallIntResult sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask) override;
  SysCallIntResult setns(int fd, int nstype) const override;
  SysCallIntResult prctl(int option, unsigned long arg2, unsigned long arg3, unsigned long arg4,
                         unsigned long arg5) override;
  SysCallIntResult landlock_create_ruleset(const void* attr, size_t size, uint32_t flags) override;
  SysCallIntResult landlock_restrict_self(int ruleset_fd, uint32_t flags) override;
};

using LinuxOsSysCallsSingleton = ThreadSafeSingleton<LinuxOsSysCallsImpl>;

} // namespace Api
} // namespace Envoy
