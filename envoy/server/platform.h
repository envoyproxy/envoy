#pragma once

#include "envoy/common/pure.h"
#include "envoy/filesystem/filesystem.h"
#include "envoy/thread/thread.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Server {

/**
 * Interface for providing platform specific implementation of OS facilities.
 */
class Platform {
public:
  virtual ~Platform() = default;

  /**
   * @return platform specific thread factory.
   */
  virtual Thread::ThreadFactory& threadFactory() PURE;

  /**
   * @return platform specific filesystem facility.
   */
  virtual Filesystem::Instance& fileSystem() PURE;

  /**
   * @return platform specific core dump facility.
   */
  virtual bool enableCoreDump() PURE;

  /**
   * Irrevocably gives up the ability of the calling thread, and of all threads that it creates
   * later, to execute programs and to gain privileges by doing so. It must be called before other
   * threads are created.
   * @return an error if the platform does not support this or if it failed.
   */
  virtual absl::Status denyExec() PURE;
};

} // namespace Server
} // namespace Envoy
