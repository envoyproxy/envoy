#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/downstream_reverse_connection_io_handle.h"

#include <algorithm>

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// DownstreamReverseConnectionIOHandle constructor implementation
DownstreamReverseConnectionIOHandle::DownstreamReverseConnectionIOHandle(
    Network::ConnectionSocketPtr socket, ReverseConnectionIOHandle* parent,
    const std::string& connection_key, uint64_t connection_id, Buffer::InstancePtr residual_bytes)
    : IoSocketHandleImpl(socket->ioHandle().fdDoNotUse()), owned_socket_(std::move(socket)),
      parent_(parent), connection_key_(connection_key), connection_id_(connection_id),
      residual_bytes_(std::move(residual_bytes)) {
  ENVOY_LOG(debug,
            "DownstreamReverseConnectionIOHandle: taking ownership of socket with FD: {} for "
            "connection key: {}",
            fd_, connection_key_);
  // Register with the parent so it can null this back-pointer if it is torn down first.
  if (parent_ != nullptr) {
    connection_info_ = parent_->connectionInfo();
    parent_->registerChildIoHandle(*this);
    auto* local_registry = parent_->getDownstreamExtension().getLocalRegistry();
    if (local_registry != nullptr) {
      local_registry_ = local_registry->weak_from_this();
      ASSERT(!local_registry_.expired(),
             "DownstreamSocketThreadLocal must be owned by a shared_ptr");
      local_registry->registerIoHandle(this);
    }
  }
}

Api::IoCallUint64Result
DownstreamReverseConnectionIOHandle::read(Buffer::Instance& buffer,
                                          std::optional<uint64_t> max_length) {
  if (residual_bytes_ != nullptr) {
    const uint64_t available = residual_bytes_->length();
    const uint64_t to_move =
        max_length.has_value() ? std::min<uint64_t>(*max_length, available) : available;
    buffer.move(*residual_bytes_, to_move);
    if (residual_bytes_->length() == 0) {
      residual_bytes_.reset();
    }
    // Residual bytes are application data, so RPING echo stops.
    ping_echo_active_ = false;
    return Api::IoCallUint64Result{to_move, Api::IoError::none()};
  }
  return RpingInterceptor::read(buffer, max_length);
}

Api::IoCallUint64Result DownstreamReverseConnectionIOHandle::readv(uint64_t max_length,
                                                                   Buffer::RawSlice* slices,
                                                                   uint64_t num_slice) {
  if (residual_bytes_ != nullptr) {
    const uint64_t to_copy = std::min<uint64_t>(max_length, residual_bytes_->length());
    uint64_t copied = 0;
    for (uint64_t i = 0; i < num_slice && copied < to_copy; i++) {
      const uint64_t n = std::min<uint64_t>(slices[i].len_, to_copy - copied);
      residual_bytes_->copyOut(copied, n, slices[i].mem_);
      copied += n;
    }
    residual_bytes_->drain(copied);
    if (residual_bytes_->length() == 0) {
      residual_bytes_.reset();
    }
    // Residual bytes are application data, so RPING echo stops.
    ping_echo_active_ = false;
    return Api::IoCallUint64Result{copied, Api::IoError::none()};
  }
  return RpingInterceptor::readv(max_length, slices, num_slice);
}

void DownstreamReverseConnectionIOHandle::initializeFileEvent(Event::Dispatcher& dispatcher,
                                                              Event::FileReadyCb cb,
                                                              Event::FileTriggerType trigger,
                                                              uint32_t events) {
  RpingInterceptor::initializeFileEvent(dispatcher, std::move(cb), trigger, events);
  activateReadForResidual(events);
}

void DownstreamReverseConnectionIOHandle::enableFileEvents(uint32_t events) {
  // This cancels a read event that is still pending.
  RpingInterceptor::enableFileEvents(events);
  activateReadForResidual(events);
}

void DownstreamReverseConnectionIOHandle::activateReadForResidual(uint32_t events) {
  if (residual_bytes_ != nullptr && (events & Event::FileReadyType::Read)) {
    activateFileEvents(Event::FileReadyType::Read);
  }
}

// DownstreamReverseConnectionIOHandle destructor implementation
DownstreamReverseConnectionIOHandle::~DownstreamReverseConnectionIOHandle() {
  ENVOY_LOG(
      debug,
      "DownstreamReverseConnectionIOHandle: destroying handle for FD: {} with connection key: {}",
      fd_, connection_key_);
  // A handle disposed without an explicit close(), for example a listener filter timeout or
  // rejection, must still run the terminal cleanup so the parent drops the tunnel key and redials.
  // close() is idempotent through its fd_ guard, so this is a no-op when close() already ran.
  close();
  if (auto local_registry = local_registry_.lock(); local_registry != nullptr) {
    local_registry->unregisterIoHandle(this);
  }
  if (parent_ != nullptr) {
    parent_->unregisterChildIoHandle(*this);
  }
  SET_SOCKET_INVALID(fd_);
}

bool DownstreamReverseConnectionIOHandle::canInitiateConnections() const {
  return parent_ != nullptr && parent_->canInitiateConnections();
}

void DownstreamReverseConnectionIOHandle::onPingMessage() {
  auto echo_rc = ReverseConnectionUtility::sendPingResponse(*this);

  if (!echo_rc.ok()) {
    ENVOY_LOG(trace, "DownstreamReverseConnectionIOHandle: failed to send RPING echo on FD: {}",
              fd_);
  } else {
    ENVOY_LOG(trace, "DownstreamReverseConnectionIOHandle: echoed RPING on FD: {}", fd_);
  }
}

// DownstreamReverseConnectionIOHandle close() implementation.
Api::IoCallUint64Result DownstreamReverseConnectionIOHandle::close() {
  ENVOY_LOG(
      debug,
      "DownstreamReverseConnectionIOHandle: closing handle for FD: {} with connection key: {}", fd_,
      connection_key_);

  // Prevent double-closing by checking if already closed.
  if (fd_ < 0) {
    ENVOY_LOG(debug,
              "DownstreamReverseConnectionIOHandle: handle already closed for connection key: {}",
              connection_key_);
    return Api::ioCallUint64ResultNoError();
  }

  // Similar to the IoSocketHandleImpl::close().
  // TODO(aakugan): Implement logic for pings from the downstream side too.
  resetFileEvents();

  // Notify the parent that this downstream connection has been closed.
  // This can trigger re-initiation of the reverse connection if needed.
  if (parent_) {
    parent_->onDownstreamConnectionClosed(connection_key_, connection_id_);
    ENVOY_LOG(
        debug,
        "DownstreamReverseConnectionIOHandle: notified parent of connection closure for key: {}",
        connection_key_);
  }

  // Reset the owned socket to properly close the connection.
  if (owned_socket_) {
    owned_socket_.reset();
  }
  SET_SOCKET_INVALID(fd_);
  return Api::ioCallUint64ResultNoError();
}

Api::SysCallIntResult DownstreamReverseConnectionIOHandle::shutdown(int how) {
  ENVOY_LOG(trace,
            "DownstreamReverseConnectionIOHandle: shutdown({}) called for FD: {} with connection "
            "key: {}",
            how, fd_, connection_key_);

  if (owned_socket_) {
    return owned_socket_->ioHandle().shutdown(how);
  }

  return Api::SysCallIntResult{0, 0};
}

void DownstreamReverseConnectionIOHandle::markTunnelDrainingAndDialReplacement() {
  if (parent_) {
    parent_->markTunnelDrainingAndDialReplacement(connection_key_, connection_id_);
  }
}

std::string DownstreamReverseConnectionIOHandle::connectionInfo() const { return connection_info_; }

void DownstreamReverseConnectionIOHandle::mergeStateInto(envoy::config::core::v3::Metadata&,
                                                         StreamInfo::FilterState& filter_state) {
  if (connection_key_.empty() ||
      filter_state.hasDataWithName(
          ReverseConnectionUtility::FILTER_STATE_INITIATOR_CONNECTION_ID)) {
    return;
  }
  filter_state.setData(ReverseConnectionUtility::FILTER_STATE_INITIATOR_CONNECTION_ID,
                       std::make_shared<Router::StringAccessorImpl>(connection_key_),
                       StreamInfo::FilterState::LifeSpan::Connection);
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
