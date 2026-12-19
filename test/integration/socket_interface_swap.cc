#include "test/integration/socket_interface_swap.h"

#include "absl/time/time.h"

namespace Envoy {

SocketInterfaceSwap::SocketInterfaceSwap(Network::Socket::Type socket_type)
    : write_matcher_(std::make_shared<IoHandleMatcher>(socket_type)),
      test_socket_interface_loader_(std::make_unique<Envoy::Network::TestSocketInterface>(
          [write_matcher =
               write_matcher_](Envoy::Network::TestIoSocketHandle* io_handle,
                               Network::Address::InstanceConstSharedPtr& peer_address_override_out)
              -> std::optional<Api::IoCallUint64Result> {
            Api::IoErrorPtr error_override =
                write_matcher->returnConnectOverride(io_handle, peer_address_override_out);
            if (error_override) {
              return Api::IoCallUint64Result(0, std::move(error_override));
            }
            return std::nullopt;
          },
          [write_matcher = write_matcher_](
              Envoy::Network::TestIoSocketHandle* io_handle, const Buffer::RawSlice*, uint64_t,
              Network::Address::InstanceConstSharedPtr& peer_address_override_out)
              -> std::optional<Api::IoCallUint64Result> {
            Api::IoErrorPtr error_override =
                write_matcher->returnOverride(io_handle, peer_address_override_out);
            if (error_override) {
              return Api::IoCallUint64Result(0, std::move(error_override));
            }
            return std::nullopt;
          },
          [write_matcher = write_matcher_](Network::IoHandle::RecvMsgOutput& output) {
            write_matcher->readOverride(output);
          },
          [write_matcher = write_matcher_](const Network::TestIoSocketHandle& io_handle) {
            return write_matcher->tcpSendQueueSizeOverride(io_handle);
          })) {}

void SocketInterfaceSwap::IoHandleMatcher::setResumeWrites() {
  absl::MutexLock lock(mutex_);
  mutex_.Await(absl::Condition(
      +[](Network::TestIoSocketHandle** matched_iohandle) { return *matched_iohandle != nullptr; },
      &matched_iohandle_));
  error_ = nullptr;
  matched_iohandle_->activateInDispatcherThread(Event::FileReadyType::Write);
}

void SocketInterfaceSwap::IoHandleMatcher::setTcpSendQueueSizeOverride(uint64_t size) {
  absl::MutexLock lock(mutex_);
  tcp_send_queue_size_override_ = size;
  tcp_send_queue_checks_ = 0;
}

std::optional<uint64_t> SocketInterfaceSwap::IoHandleMatcher::tcpSendQueueSizeOverride(
    const Network::TestIoSocketHandle& io_handle) {
  absl::MutexLock lock(mutex_);
  if (&io_handle == matched_iohandle_ && tcp_send_queue_size_override_) {
    ++tcp_send_queue_checks_;
    return tcp_send_queue_size_override_;
  }
  return std::nullopt;
}

bool SocketInterfaceSwap::IoHandleMatcher::waitForTcpSendQueueChecks(
    uint32_t count, std::chrono::milliseconds timeout) {
  absl::MutexLock lock(mutex_);
  const auto checked = [this, count]() ABSL_SHARED_LOCKS_REQUIRED(mutex_) {
    mutex_.AssertHeld();
    return tcp_send_queue_checks_ >= count;
  };
  return mutex_.AwaitWithTimeout(absl::Condition(&checked), absl::FromChrono(timeout));
}

} // namespace Envoy
