#include "source/extensions/quic/connection_id_generator/listener_generation/scoped_fd.h"

#include <utility>

#include "source/common/api/os_sys_calls_impl.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {

ScopedFd::ScopedFd(os_fd_t fd) : fd_(fd) {}

ScopedFd::~ScopedFd() { close(); }

ScopedFd::ScopedFd(ScopedFd&& other) noexcept : fd_(std::exchange(other.fd_, INVALID_SOCKET)) {}

ScopedFd& ScopedFd::operator=(ScopedFd&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = std::exchange(other.fd_, INVALID_SOCKET);
  }
  return *this;
}

os_fd_t ScopedFd::fd() const { return fd_; }

bool ScopedFd::isValid() const { return SOCKET_VALID(fd_); }

void ScopedFd::close() {
  if (SOCKET_VALID(fd_)) {
    Api::OsSysCallsSingleton::get().close(fd_);
    fd_ = INVALID_SOCKET;
  }
}

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
