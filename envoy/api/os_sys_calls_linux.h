#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#if !defined(__linux__)
#error "Linux platform file is part of non-Linux build."
#endif

#include <sched.h>

#include "envoy/api/os_sys_calls_common.h"
#include "envoy/common/pure.h"

namespace Envoy {
namespace Api {

class LinuxOsSysCalls {
public:
  virtual ~LinuxOsSysCalls() = default;

  /**
   * @see man 2 setns
   */
  virtual SysCallIntResult setns(int fd, int nstype) const PURE;

  /**
   * @see sched_getaffinity (man 2 sched_getaffinity)
   */
  virtual SysCallIntResult sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask) PURE;

  /**
   * @see man 2 prctl
   */
  virtual SysCallIntResult prctl(int option, unsigned long arg2, unsigned long arg3,
                                 unsigned long arg4, unsigned long arg5) PURE;

  /**
   * @see man 2 landlock_create_ruleset
   */
  virtual SysCallIntResult landlock_create_ruleset(const void* attr, size_t size,
                                                   uint32_t flags) PURE;

  /**
   * @see man 2 landlock_restrict_self
   */
  virtual SysCallIntResult landlock_restrict_self(int ruleset_fd, uint32_t flags) PURE;
};

using LinuxOsSysCallsPtr = std::unique_ptr<LinuxOsSysCalls>;

} // namespace Api
} // namespace Envoy
