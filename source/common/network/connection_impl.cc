#include "source/common/network/connection_impl.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <memory>

#include "envoy/common/exception.h"
#include "envoy/common/platform.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/event/scaled_range_timer_manager.h"
#include "envoy/event/timer.h"
#include "envoy/network/filter.h"
#include "envoy/network/socket.h"

#include "source/common/common/assert.h"
#include "source/common/common/dump_state_utils.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_socket_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/cleanup/cleanup.h"

namespace Envoy {
namespace Network {
namespace {

constexpr absl::string_view kTransportSocketConnectTimeoutTerminationDetails =
    "transport socket timeout was reached";
constexpr std::chrono::milliseconds kMaxResetDrainPollInterval(200);

std::ostream& operator<<(std::ostream& os, Connection::State connection_state) {
  switch (connection_state) {
  case Connection::State::Open:
    return os << "Open";
  case Connection::State::Closing:
    return os << "Closing";
  case Connection::State::Closed:
    return os << "Closed";
  }
  return os;
}

} // namespace

void ConnectionImplUtility::updateBufferStats(uint64_t delta, uint64_t new_total,
                                              uint64_t& previous_total, Stats::Counter& stat_total,
                                              Stats::Gauge& stat_current) {
  if (delta) {
    stat_total.add(delta);
  }

  if (new_total != previous_total) {
    if (new_total > previous_total) {
      stat_current.add(new_total - previous_total);
    } else {
      stat_current.sub(previous_total - new_total);
    }

    previous_total = new_total;
  }
}

std::atomic<uint64_t> ConnectionImpl::next_global_id_;

ConnectionImpl::ConnectionImpl(Event::Dispatcher& dispatcher, ConnectionSocketPtr&& socket,
                               TransportSocketPtr&& transport_socket,
                               StreamInfo::StreamInfo& stream_info, bool connected)
    : ConnectionImplBase(dispatcher, next_global_id_++),
      transport_socket_(std::move(transport_socket)), socket_(std::move(socket)),
      stream_info_(stream_info), filter_manager_(*this, *socket_),
      write_buffer_(dispatcher.getWatermarkFactory().createBuffer(
          [this]() -> void { this->onWriteBufferLowWatermark(); },
          [this]() -> void { this->onWriteBufferHighWatermark(); },
          []() -> void { /* TODO(adisuissa): Handle overflow watermark */ })),
      read_buffer_(dispatcher.getWatermarkFactory().createBuffer(
          [this]() -> void { this->onReadBufferLowWatermark(); },
          [this]() -> void { this->onReadBufferHighWatermark(); },
          []() -> void { /* TODO(adisuissa): Handle overflow watermark */ })),
      enable_close_through_filter_manager_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.connection_close_through_filter_manager")) {

  if (!connected) {
    connecting_ = true;
  }
  if (!socket_->isOpen()) {
    IS_ENVOY_BUG("Client socket failure");
    return;
  }

  Event::FileTriggerType trigger = Event::PlatformDefaultTriggerType;

  // We never ask for both early close and read at the same time. If we are reading, we want to
  // consume all available data.
  socket_->ioHandle().initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        onFileEvent(events);
        return absl::OkStatus();
      },
      trigger, Event::FileReadyType::Read | Event::FileReadyType::Write);

  transport_socket_->setTransportSocketCallbacks(*this);

  // TODO(soulxu): generate the connection id inside the addressProvider directly,
  // then we don't need a setter or any of the optional stuff.
  socket_->connectionInfoProvider().setConnectionID(id());
  socket_->connectionInfoProvider().setSslConnection(transport_socket_->ssl());
}

ConnectionImpl::~ConnectionImpl() {
  ASSERT(!socket_->isOpen() && delayed_close_timer_ == nullptr,
         "ConnectionImpl destroyed with open socket and/or active timer");

  // In general we assume that owning code has called close() previously to the destructor being
  // run. This generally must be done so that callbacks run in the correct context (vs. deferred
  // deletion). Hence the assert above. However, call close() here just to be completely sure that
  // the fd is closed and make it more likely that we crash from a bad close callback.
  close(ConnectionCloseType::NoFlush);
  // Ensure that the access log is written.
  ensureAccessLogWritten();
}

void ConnectionImpl::addWriteFilter(WriteFilterSharedPtr filter) {
  filter_manager_.addWriteFilter(filter);
}

void ConnectionImpl::addFilter(FilterSharedPtr filter) { filter_manager_.addFilter(filter); }

void ConnectionImpl::addReadFilter(ReadFilterSharedPtr filter) {
  filter_manager_.addReadFilter(filter);
}

void ConnectionImpl::removeReadFilter(ReadFilterSharedPtr filter) {
  filter_manager_.removeReadFilter(filter);
}

bool ConnectionImpl::initializeReadFilters() { return filter_manager_.initializeReadFilters(); }

void ConnectionImpl::addAccessLogHandler(AccessLog::InstanceSharedPtr handler) {
  filter_manager_.addAccessLogHandler(handler);
}

void ConnectionImpl::ensureAccessLogWritten() {
  if (!access_log_written_) {
    access_log_written_ = true;
    filter_manager_.log(AccessLog::AccessLogType::TcpConnectionEnd);
  }
}

void ConnectionImpl::close(ConnectionCloseType type) {
  if (!socket_->isOpen()) {
    ENVOY_CONN_LOG_EVENT(debug, "connection_closing", "Not closing conn, socket is not open",
                         *this);
    if (socket_creation_failure_close_pending_) {
      socket_creation_failure_close_pending_ = false;
      connecting_ = false;
      ConnectionImpl::raiseEvent(ConnectionEvent::LocalClose);
    }
    return;
  }

  // The connection is closed by Envoy by sending RST, and the connection is closed immediately.
  if (type == ConnectionCloseType::AbortReset) {
    ENVOY_CONN_LOG(
        trace, "connection closing type=AbortReset, setting LocalReset to the detected close type.",
        *this);
    setDetectedCloseType(StreamInfo::DetectedCloseType::LocalReset);
    closeSocket(ConnectionEvent::LocalClose);
    return;
  }

  if (type == ConnectionCloseType::Abort || type == ConnectionCloseType::NoFlush) {
    closeInternal(type);
    return;
  }

  if (resetDrainRequested()) {
    return;
  }

  // Abortive closes bypass the filter manager.
  ASSERT(type == ConnectionCloseType::FlushWrite ||
         type == ConnectionCloseType::FlushWriteAndDelay);
  closeThroughFilterManager(ConnectionCloseAction{ConnectionEvent::LocalClose, false, type});
}

void ConnectionImpl::closeInternal(ConnectionCloseType type) {
  if (!socket_->isOpen()) {
    return;
  }

  if (resetDrainRequested()) {
    closeConnectionImmediately();
    return;
  }

  uint64_t data_to_write = write_buffer_->length();
  ENVOY_CONN_LOG_EVENT(debug, "connection_closing", "closing data_to_write={} type={}", *this,
                       data_to_write, enumToInt(type));

  const bool delayed_close_timeout_set = delayed_close_timeout_.count() > 0;
  if (data_to_write == 0 || type == ConnectionCloseType::NoFlush ||
      type == ConnectionCloseType::Abort || !transport_socket_->canFlushClose()) {
    if (data_to_write > 0 && type != ConnectionCloseType::Abort) {
      // We aren't going to wait to flush, but try to write as much as we can if there is pending
      // data.
      transport_socket_->doWrite(*write_buffer_, true);
    }

    if (type != ConnectionCloseType::FlushWriteAndDelay || !delayed_close_timeout_set) {
      closeConnectionImmediately();
      return;
    }
    // The socket is being closed and either there is no more data to write or the data can not be
    // flushed (!transport_socket_->canFlushClose()). Since a delayed close has been requested,
    // start the delayed close timer if it hasn't been done already by a previous close().
    // NOTE: Even though the delayed_close_state_ is being set to CloseAfterFlushAndWait, since
    // a write event is not being registered for the socket, this logic is simply setting the
    // timer and waiting for it to trigger to close the socket.
    if (!inDelayedClose()) {
      initializeDelayedCloseTimer();
      delayed_close_state_ = DelayedCloseState::CloseAfterFlushAndWait;
      // Monitor for the peer closing the connection.
      ioHandle().enableFileEvents(enable_half_close_ ? 0 : Event::FileReadyType::Closed);
    }
    return;
  }

  ASSERT(type == ConnectionCloseType::FlushWrite ||
         type == ConnectionCloseType::FlushWriteAndDelay);

  // If there is a pending delayed close, simply update the delayed close state.
  //
  // An example of this condition manifests when a downstream connection is closed early by Envoy,
  // such as when a route can't be matched:
  //   In ConnectionManagerImpl::onData()
  //     1) Via codec_->dispatch(), a local reply with a 404 is sent to the client
  //       a) ConnectionManagerImpl::doEndStream() issues the first connection close() via
  //          ConnectionManagerImpl::checkForDeferredClose()
  //     2) A second close is issued by a subsequent call to
  //        ConnectionManagerImpl::checkForDeferredClose() prior to returning from onData()
  if (inDelayedClose()) {
    // Validate that a delayed close timer is already enabled unless it was disabled via
    // configuration.
    ASSERT(!delayed_close_timeout_set || delayed_close_timer_ != nullptr);
    if (type == ConnectionCloseType::FlushWrite || !delayed_close_timeout_set) {
      delayed_close_state_ = DelayedCloseState::CloseAfterFlush;
    } else {
      delayed_close_state_ = DelayedCloseState::CloseAfterFlushAndWait;
    }
    return;
  }

  // NOTE: At this point, it's already been validated that the connection is not already in
  // delayed close processing and therefore the timer has not yet been created.
  if (delayed_close_timeout_set) {
    initializeDelayedCloseTimer();
    delayed_close_state_ = (type == ConnectionCloseType::FlushWrite)
                               ? DelayedCloseState::CloseAfterFlush
                               : DelayedCloseState::CloseAfterFlushAndWait;
  } else {
    delayed_close_state_ = DelayedCloseState::CloseAfterFlush;
  }

  ioHandle().enableFileEvents(Event::FileReadyType::Write |
                              (enable_half_close_ ? 0 : Event::FileReadyType::Closed));
}

bool ConnectionImpl::closeWithFlushThenReset(std::chrono::milliseconds timeout) {
  if (!socket_->isOpen() || resetDrainRequested()) {
    return false;
  }
  const bool close_pending = inDelayedClose() || filter_manager_.pendingClose();
  if (timeout.count() <= 0 || !transport_socket_->canFlushClose() ||
      socket_->addressType() != Address::Type::Ip ||
      (close_pending && !ioHandle().tcpSendQueueSize())) {
    if (!close_pending) {
      close(ConnectionCloseType::AbortReset);
    }
    return false;
  }

  // A graceful close may already be latched. Its eventual callback starts the reset drain.
  delayed_close_state_ = DelayedCloseState::ResetWaitingForFilters;
  closeThroughFilterManager(
      ConnectionCloseAction{ConnectionEvent::LocalClose, false, ConnectionCloseType::FlushWrite});
  if (!socket_->isOpen()) {
    return false;
  }
  if (resetWaitingForFilters()) {
    if (!ioHandle().tcpSendQueueSize()) {
      close(ConnectionCloseType::AbortReset);
      return false;
    }
    updateResetDrainFileEvents();
  }

  if (delayed_close_timer_) {
    delayed_close_timer_->disableTimer();
  }
  delayed_close_timer_ = dispatcher_.createTimer([this] { onResetDrainTimeout(); });
  delayed_close_timer_->enableTimer(timeout);
  read_buffer_->drain(read_buffer_->length());
  updateReadBufferStats(0, 0);
  return true;
}

void ConnectionImpl::closeConnection(ConnectionCloseAction close_action) {
  ASSERT(close_action.isLocalClose() || close_action.isRemoteClose());
  if (resetWaitingForFilters() && close_action.isLocalClose()) {
    startResetDrain();
  } else if (close_action.closeSocket()) {
    closeSocket(close_action.event_);
  } else {
    ASSERT(close_action.isLocalClose());
    closeInternal(close_action.type_);
  }
}

void ConnectionImpl::startResetDrain() {
  const auto pending = ioHandle().tcpSendQueueSize();
  if (!pending || (*pending == 0 && write_buffer_->length() == 0)) {
    close(ConnectionCloseType::AbortReset);
    return;
  }

  delayed_close_state_ = DelayedCloseState::ResetAfterFlush;
  updateResetDrainFileEvents();
  if (write_buffer_->length() == 0) {
    scheduleResetDrainPoll();
  }
}

void ConnectionImpl::updateResetDrainFileEvents() {
  ioHandle().enableFileEvents(
      (read_end_stream_ ? 0 : Event::FileReadyType::Read) |
      (resetWaitingForFilters() || write_buffer_->length() != 0 ? Event::FileReadyType::Write : 0));
}

void ConnectionImpl::checkResetDrain() {
  // Read events stop after a downstream FIN. Check for a subsequent reset while polling.
  if (read_end_stream_) {
    int error = 0;
    socklen_t error_size = sizeof(error);
    if (socket_->getSocketOption(SOL_SOCKET, SO_ERROR, &error, &error_size).return_value_ == 0 &&
        error != 0) {
#ifdef __linux__
      // Linux reports a reset in CLOSE_WAIT as EPIPE.
      if (error == EPIPE) {
        error = SOCKET_ERROR_CONNRESET;
      }
#endif
      if (error != SOCKET_ERROR_AGAIN && IoSocketError::create(error)->getErrorCode() ==
                                             Api::IoError::IoErrorCode::ConnectionReset) {
        setDetectedCloseType(StreamInfo::DetectedCloseType::RemoteReset);
        closeSocket(ConnectionEvent::RemoteClose);
      } else {
        // The connection may still be alive, so a FIN would look like a clean end of the stream.
        closeConnectionImmediately();
      }
      return;
    }
  }

  // After writes leave Envoy's buffer, an abortive close can still discard unacknowledged bytes.
  const auto pending = ioHandle().tcpSendQueueSize();
  if (!pending || *pending == 0) {
    closeConnectionImmediately();
    return;
  }
  scheduleResetDrainPoll();
}

void ConnectionImpl::scheduleResetDrainPoll() {
  if (reset_drain_poll_timer_ == nullptr) {
    reset_drain_poll_timer_ = dispatcher_.createTimer([this] { checkResetDrain(); });
  }
  reset_drain_poll_timer_->enableTimer(reset_drain_poll_interval_);
  reset_drain_poll_interval_ = std::min(2 * reset_drain_poll_interval_, kMaxResetDrainPollInterval);
}

void ConnectionImpl::onResetDrainTimeout() {
  delayed_close_timer_.reset();
  closeConnectionImmediatelyWithDetails(StreamInfo::LocalCloseReasons::get().ResetDrainTimeout);
}

void ConnectionImpl::discardResetDrainInput() {
  const IoResult result = transport_socket_->doRead(*read_buffer_);
  read_buffer_->drain(read_buffer_->length());
  updateReadBufferStats(result.bytes_processed_, 0);

  if (result.err_code_ == Api::IoError::IoErrorCode::ConnectionReset) {
    setDetectedCloseType(StreamInfo::DetectedCloseType::RemoteReset);
    closeSocket(ConnectionEvent::RemoteClose);
  } else if (result.err_code_ == Api::IoError::IoErrorCode::Interrupt) {
    ioHandle().activateFileEvents(Event::FileReadyType::Read);
  } else if (result.action_ == PostIoAction::Close) {
    closeConnectionImmediately();
  } else if (result.end_stream_read_) {
    read_end_stream_ = true;
    updateResetDrainFileEvents();
  }
}

void ConnectionImpl::onBufferHighWatermarkTimeout() {
  ENVOY_CONN_LOG(debug, "buffer high watermark timeout reached", *this);
  if (!socket_->isOpen()) {
    return;
  }
  closeConnectionImmediatelyWithDetails(
      StreamInfo::LocalCloseReasons::get().BufferHighWatermarkTimeout);
}

void ConnectionImpl::scheduleBufferHighWatermarkTimeout() {
  if (buffer_high_watermark_timeout_.count() == 0) {
    return;
  }

  if (buffer_high_watermark_timer_ == nullptr) {
    buffer_high_watermark_timer_ =
        dispatcher_.createTimer([this]() -> void { onBufferHighWatermarkTimeout(); });
  }

  if (!buffer_high_watermark_timer_->enabled()) {
    ENVOY_CONN_LOG(debug, "scheduling buffer high watermark timeout", *this);
    buffer_high_watermark_timer_->enableTimer(buffer_high_watermark_timeout_);
  }
}

void ConnectionImpl::maybeCancelBufferHighWatermarkTimeout() {
  if (buffer_high_watermark_timer_ == nullptr || !buffer_high_watermark_timer_->enabled()) {
    return;
  }

  if (!write_buffer_->highWatermarkTriggered() && !read_buffer_->highWatermarkTriggered()) {
    ENVOY_CONN_LOG(debug, "cancelling buffer high watermark timeout", *this);
    buffer_high_watermark_timer_->disableTimer();
  }
}

Connection::State ConnectionImpl::state() const {
  if (!socket_->isOpen()) {
    return State::Closed;
  } else if (inDelayedClose()) {
    return State::Closing;
  } else {
    return State::Open;
  }
}

void ConnectionImpl::closeConnectionImmediately() {
  if (resetDrainRequested()) {
    setDetectedCloseType(StreamInfo::DetectedCloseType::LocalReset);
  }
  closeSocket(ConnectionEvent::LocalClose);
}

void ConnectionImpl::setTransportSocketIsReadable() {
  ASSERT(dispatcher_.isThreadSafe());
  // Remember that the transport requested read resumption, in case the resumption event is not
  // scheduled immediately or is "lost" because read was disabled.
  transport_wants_read_ = true;
  // Only schedule a read activation if the connection is not read disabled to avoid spurious
  // wakeups. When read disabled, the connection will not read from the transport, and limit
  // dispatch to the current contents of the read buffer if its high-watermark is triggered and
  // dispatch_buffered_data_ is set.
  if (read_disable_count_ == 0 || resetDrainRequested()) {
    ioHandle().activateFileEvents(Event::FileReadyType::Read);
  }
}

bool ConnectionImpl::filterChainWantsData() {
  return read_disable_count_ == 0 ||
         (read_disable_count_ == 1 && read_buffer_->highWatermarkTriggered());
}

void ConnectionImpl::setDetectedCloseType(StreamInfo::DetectedCloseType close_type) {
  detected_close_type_ = close_type;
}

void ConnectionImpl::closeThroughFilterManager(ConnectionCloseAction close_action) {
  if (!socket_->isOpen()) {
    return;
  }

  if (!enable_close_through_filter_manager_) {
    ENVOY_CONN_LOG(trace, "connection is closing not through the filter manager", *this);
    closeConnection(close_action);
    return;
  }

  ENVOY_CONN_LOG(trace, "connection is closing through the filter manager", *this);
  filter_manager_.onConnectionClose(close_action);
}

void ConnectionImpl::closeSocket(ConnectionEvent close_type) {
  if (!socket_->isOpen()) {
    ENVOY_CONN_LOG(trace, "closeSocket: socket is not open, returning", *this);
    return;
  }

  // No need for a delayed close (if pending) now that the socket is being closed.
  if (delayed_close_timer_) {
    delayed_close_timer_->disableTimer();
    delayed_close_timer_ = nullptr;
  }
  if (reset_drain_poll_timer_) {
    reset_drain_poll_timer_->disableTimer();
    reset_drain_poll_timer_.reset();
  }

  ENVOY_CONN_LOG(debug, "closing socket: {}", *this, static_cast<uint32_t>(close_type));
  const bool abort_reset = detected_close_type_ == StreamInfo::DetectedCloseType::RemoteReset ||
                           detected_close_type_ == StreamInfo::DetectedCloseType::LocalReset;
  transport_socket_->closeSocket(close_type, abort_reset);

  // Drain input and output buffers.
  updateReadBufferStats(0, 0);
  updateWriteBufferStats(0, 0);

  // As the socket closes, drain any remaining data.
  // The data won't be written out at this point, and where there are reference
  // counted buffer fragments, it helps avoid lifetime issues with the
  // connection outlasting the subscriber.
  write_buffer_->drain(write_buffer_->length());

  connection_stats_.reset();

  if (abort_reset) {
    socket_->setAbortiveClose();
  }

  // It is safe to call close() since there is an IO handle check.
  socket_->close();

  // Propagate transport failure reason to StreamInfo before raising close events,
  // ensuring it's available to all filters and access loggers.
  // Only set if we have a valid failure reason to avoid accessing potentially invalid state.
  absl::string_view failure_reason = transportFailureReason();
  if (!failure_reason.empty()) {
    stream_info_.setDownstreamTransportFailureReason(failure_reason);
  }

  // Call the base class directly as close() is called in the destructor.
  ConnectionImpl::raiseEvent(close_type);
}

void ConnectionImpl::onConnected() {
  ASSERT(!connecting_);
  transport_socket_->onConnected();
}

void ConnectionImpl::noDelay(bool enable) {
  // There are cases where a connection to localhost can immediately fail (e.g., if the other end
  // does not have enough fds, reaches a backlog limit, etc.). Because we run with deferred error
  // events, the calling code may not yet know that the connection has failed. This is one call
  // where we go outside of libevent and hit the fd directly and this case can fail if the fd is
  // invalid. For this call instead of plumbing through logic that will immediately indicate that a
  // connect failed, we will just ignore the noDelay() call if the socket is invalid since error is
  // going to be raised shortly anyway and it makes the calling code simpler.
  if (!socket_->isOpen()) {
    return;
  }

  // Don't set NODELAY for unix domain sockets or internal socket.
  if (socket_->addressType() != Address::Type::Ip) {
    return;
  }

  // Set NODELAY
  int new_value = enable;
  Api::SysCallIntResult result =
      socket_->setSocketOption(IPPROTO_TCP, TCP_NODELAY, &new_value, sizeof(new_value));
#if defined(__APPLE__)
  if (SOCKET_FAILURE(result.return_value_) && result.errno_ == SOCKET_ERROR_INVAL) {
    // Sometimes occurs when the connection is not yet fully formed. Empirically, TCP_NODELAY is
    // enabled despite this result.
    return;
  }
#elif defined(WIN32)
  if (SOCKET_FAILURE(result.return_value_) &&
      (result.errno_ == SOCKET_ERROR_AGAIN || result.errno_ == SOCKET_ERROR_INVAL)) {
    // Sometimes occurs when the connection is not yet fully formed. Empirically, TCP_NODELAY is
    // enabled despite this result.
    return;
  }
#endif

  RELEASE_ASSERT(result.return_value_ == 0,
                 fmt::format("Failed to set TCP_NODELAY with error {}, {}", result.errno_,
                             errorDetails(result.errno_)));
}

void ConnectionImpl::onRead(uint64_t read_buffer_size) {
  ASSERT(dispatcher_.isThreadSafe());
  // Do not read the data from the socket if the connection is in delay closed,
  // high watermark is called, or is closing through filter manager.
  if (inDelayedClose() || !filterChainWantsData() ||
      (enable_close_through_filter_manager_ && filter_manager_.pendingClose())) {
    return;
  }
  ASSERT(socket_->isOpen());

  if (read_buffer_size == 0 && !read_end_stream_) {
    return;
  }

  if (read_end_stream_) {
    // read() on a raw socket will repeatedly return 0 (EOF) once EOF has
    // occurred, so filter out the repeats so that filters don't have
    // to handle repeats.
    //
    // I don't know of any cases where this actually happens (we should stop
    // reading the socket after EOF), but this check guards against any bugs
    // in ConnectionImpl or strangeness in the OS events (epoll, kqueue, etc)
    // and maintains the guarantee for filters.
    if (read_end_stream_raised_) {
      // No further data can be delivered after end_stream
      ASSERT(read_buffer_size == 0);
      return;
    }
    read_end_stream_raised_ = true;
  }

  filter_manager_.onRead();
}

void ConnectionImpl::enableHalfClose(bool enabled) {
  // This code doesn't correctly ensure that EV_CLOSE isn't set if reading is disabled
  // when enabling half-close. This could be fixed, but isn't needed right now, so just
  // ASSERT that it doesn't happen.
  ASSERT(!enabled || read_disable_count_ == 0);

  enable_half_close_ = enabled;
}

Connection::ReadDisableStatus ConnectionImpl::readDisable(bool disable) {
  // Calls to readEnabled on a closed socket are considered to be an error.
  ASSERT(state() == State::Open || socket_creation_failure_close_pending_);

  if (resetWaitingForFilters()) {
    return ReadDisableStatus::NoTransition;
  }

  ENVOY_CONN_LOG(trace, "readDisable: disable={} disable_count={} state={} buffer_length={}", *this,
                 disable, read_disable_count_, static_cast<int>(state()), read_buffer_->length());

  // When we disable reads, we still allow for early close notifications (the equivalent of
  // `EPOLLRDHUP` for an epoll backend). For backends that support it, this allows us to apply
  // back pressure at the kernel layer, but still get timely notification of a FIN. Note that
  // we are not guaranteed to get notified, so even if the remote has closed, we may not know
  // until we try to write. Further note that currently we optionally don't correctly handle half
  // closed TCP connections in the sense that we assume that a remote FIN means the remote intends a
  // full close.
  if (disable) {
    ++read_disable_count_;

    if (state() != State::Open) {
      // If readDisable is called on a closed connection, do not crash.
      return ReadDisableStatus::NoTransition;
    }

    if (read_disable_count_ > 1) {
      // The socket has already been read disabled.
      return ReadDisableStatus::StillReadDisabled;
    }

    // If half-close semantics are enabled, we never want early close notifications; we
    // always want to read all available data, even if the other side has closed.
    if (detect_early_close_ && !enable_half_close_) {
      ioHandle().enableFileEvents(Event::FileReadyType::Write | Event::FileReadyType::Closed);
    } else {
      ioHandle().enableFileEvents(Event::FileReadyType::Write);
    }

    return ReadDisableStatus::TransitionedToReadDisabled;
  } else {
    ASSERT(read_disable_count_ != 0);
    --read_disable_count_;
    if (state() != State::Open) {
      // If readDisable is called on a closed connection, do not crash.
      return ReadDisableStatus::NoTransition;
    }

    auto read_disable_status = ReadDisableStatus::StillReadDisabled;
    if (read_disable_count_ == 0) {
      // We never ask for both early close and read at the same time. If we are reading, we want to
      // consume all available data.
      ioHandle().enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write);
      read_disable_status = ReadDisableStatus::TransitionedToReadEnabled;
    }

    if (filterChainWantsData() && (read_buffer_->length() > 0 || transport_wants_read_)) {
      // Sanity check: resumption with read_disable_count_ > 0 should only happen if the read
      // buffer's high watermark has triggered.
      ASSERT(read_buffer_->length() > 0 || read_disable_count_ == 0);

      // If the read_buffer_ is not empty or transport_wants_read_ is true, the connection may be
      // able to process additional bytes even if there is no data in the kernel to kick off the
      // filter chain. Alternately the connection may need read resumption while read disabled and
      // not registered for read events because the read buffer's high-watermark has triggered. To
      // handle these cases, directly schedule a fake read event to make sure the buffered data in
      // the read buffer or in transport socket internal buffers gets processed regardless and
      // ensure that we dispatch it via onRead.
      dispatch_buffered_data_ = true;
      ioHandle().activateFileEvents(Event::FileReadyType::Read);
    }

    return read_disable_status;
  }
}

void ConnectionImpl::raiseEvent(ConnectionEvent event) {
  ENVOY_CONN_LOG(trace, "raising connection event {}", *this, static_cast<int>(event));
  ConnectionImplBase::raiseConnectionEvent(event);
  // We may have pending data in the write buffer on transport handshake
  // completion, which may also have completed in the context of onReadReady(),
  // where no check of the write buffer is made. Provide an opportunity to flush
  // here. If connection write is not ready, this is harmless. We should only do
  // this if we're still open (the above callbacks may have closed).
  if (event == ConnectionEvent::Connected) {
    flushWriteBuffer();
  }
}

bool ConnectionImpl::readEnabled() const {
  // Calls to readEnabled on a closed socket are considered to be an error.
  ASSERT(state() == State::Open);
  ASSERT(dispatcher_.isThreadSafe());
  return read_disable_count_ == 0;
}

void ConnectionImpl::addBytesSentCallback(BytesSentCb cb) {
  bytes_sent_callbacks_.emplace_back(cb);
}

void ConnectionImpl::rawWrite(Buffer::Instance& data, bool end_stream) {
  write(data, end_stream, false);
}

void ConnectionImpl::write(Buffer::Instance& data, bool end_stream) {
  write(data, end_stream, true);
}

void ConnectionImpl::write(Buffer::Instance& data, bool end_stream, bool through_filter_chain) {
  ASSERT(!end_stream || enable_half_close_);
  ASSERT(dispatcher_.isThreadSafe());

  if (drainingForReset()) {
    data.drain(data.length());
    return;
  }

  if (write_end_stream_) {
    // It is an API violation to write more data after writing end_stream, but a duplicate
    // end_stream with no data is harmless. This catches misuse of the API that could result in data
    // being lost.
    ASSERT(data.length() == 0 && end_stream);

    return;
  }

  if (through_filter_chain) {
    // NOTE: This is kind of a hack, but currently we don't support restart/continue on the write
    //       path, so we just pass around the buffer passed to us in this function. If we ever
    //       support buffer/restart/continue on the write path this needs to get more complicated.
    // A nested write must leave the outer filter iteration's buffer and end stream intact.
    auto* outer_write_buffer = current_write_buffer_;
    const bool outer_write_end_stream = current_write_end_stream_;
    current_write_buffer_ = &data;
    current_write_end_stream_ = end_stream;
    FilterStatus status = filter_manager_.onWrite();
    current_write_buffer_ = outer_write_buffer;
    current_write_end_stream_ = outer_write_end_stream;

    if (FilterStatus::StopIteration == status) {
      return;
    }
  }

  write_end_stream_ = end_stream;
  if (data.length() > 0 || end_stream) {
    ENVOY_CONN_LOG(trace, "writing {} bytes, end_stream {}", *this, data.length(), end_stream);
    // TODO(mattklein123): All data currently gets moved from the source buffer to the write buffer.
    // This can lead to inefficient behavior if writing a bunch of small chunks. In this case, it
    // would likely be more efficient to copy data below a certain size. VERY IMPORTANT: If this is
    // ever changed, read the comment in SslSocket::doWrite() VERY carefully. That code assumes that
    // we never change existing write_buffer_ chain elements between calls to SSL_write(). That code
    // might need to change if we ever copy here.
    write_buffer_->move(data);

    // Activating a write event before the socket is connected has the side-effect of tricking
    // doWriteReady into thinking the socket is connected. On macOS, the underlying write may fail
    // with a connection error if a call to write(2) occurs before the connection is completed.
    if (!connecting_ && socket_->isOpen()) {
      ioHandle().activateFileEvents(Event::FileReadyType::Write);
    }
  }
}

void ConnectionImpl::setBufferLimits(uint32_t limit) {
  read_buffer_limit_ = limit;

  // Due to the fact that writes to the connection and flushing data from the connection are done
  // asynchronously, we have the option of either setting the watermarks aggressively, and regularly
  // enabling/disabling reads from the socket, or allowing more data, but then not triggering
  // based on watermarks until 2x the data is buffered in the common case. Given these are all soft
  // limits we err on the side of buffering more triggering watermark callbacks less often.
  //
  // Given the current implementation for straight up TCP proxying, the common case is reading
  // |limit| bytes through the socket, passing |limit| bytes to the connection and the immediately
  // draining |limit| bytes to the socket. Triggering the high watermarks and then immediately
  // triggering the low watermarks would be expensive, but we narrowly avoid triggering high
  // watermark when moving |limit| bytes through the connection because the high watermark
  // computation checks if the size of the buffer exceeds the high watermark value.
  if (limit > 0) {
    write_buffer_->setWatermarks(limit);
    read_buffer_->setWatermarks(limit);
  }
}

void ConnectionImpl::setBufferHighWatermarkTimeout(std::chrono::milliseconds timeout) {
  if (timeout == buffer_high_watermark_timeout_) {
    return;
  }

  buffer_high_watermark_timeout_ = timeout;

  if (buffer_high_watermark_timer_ != nullptr && buffer_high_watermark_timer_->enabled()) {
    buffer_high_watermark_timer_->disableTimer();
  }

  if (state() == State::Open &&
      (write_buffer_->highWatermarkTriggered() || read_buffer_->highWatermarkTriggered())) {
    scheduleBufferHighWatermarkTimeout();
  }
}

void ConnectionImpl::onReadBufferLowWatermark() {
  ENVOY_CONN_LOG(debug, "onBelowReadBufferLowWatermark", *this);
  const bool open = state() == State::Open;
  if (open) {
    readDisable(false);
  }
  if (open || resetDrainRequested()) {
    maybeCancelBufferHighWatermarkTimeout();
  }
}

void ConnectionImpl::onReadBufferHighWatermark() {
  ENVOY_CONN_LOG(debug, "onAboveReadBufferHighWatermark", *this);
  if (state() == State::Open && !resetDrainRequested()) {
    readDisable(true);
    scheduleBufferHighWatermarkTimeout();
  }
}

void ConnectionImpl::onWriteBufferLowWatermark() {
  ENVOY_CONN_LOG(debug, "onBelowWriteBufferLowWatermark", *this);
  if (state() == State::Open || resetDrainRequested()) {
    maybeCancelBufferHighWatermarkTimeout();
  }
  onFilterBelowLowWatermark();
}

void ConnectionImpl::onWriteBufferHighWatermark() {
  ENVOY_CONN_LOG(debug, "onAboveWriteBufferHighWatermark", *this);
  if (state() == State::Open) {
    scheduleBufferHighWatermarkTimeout();
  }
  onFilterAboveHighWatermark();
}

void ConnectionImpl::setFailureReason(absl::string_view failure_reason) {
  if (!transport_socket_->failureReason().empty()) {
    failure_reason_ = absl::StrCat(failure_reason, ". ", transport_socket_->failureReason());
  } else {
    failure_reason_ = std::string(failure_reason);
  }
}

void ConnectionImpl::onFileEvent(uint32_t events) {
  ScopeTrackerScopeState scope(this, this->dispatcher_);
  ENVOY_CONN_LOG(trace, "socket event: {}", *this, events);

  if (immediate_error_event_ == ConnectionEvent::LocalClose ||
      immediate_error_event_ == ConnectionEvent::RemoteClose) {
    if (bind_error_) {
      ENVOY_CONN_LOG(debug, "raising bind error", *this);
      // Update stats here, rather than on bind failure, to give the caller a chance to
      // setConnectionStats.
      if (connection_stats_ && connection_stats_->bind_errors_) {
        connection_stats_->bind_errors_->inc();
      }
    } else {
      ENVOY_CONN_LOG(debug, "raising immediate error", *this);
    }
    closeSocket(immediate_error_event_);
    return;
  }

  if (events & Event::FileReadyType::Closed) {
    // We never ask for both early close and read at the same time. If we are reading, we want to
    // consume all available data.
    ASSERT(!(events & Event::FileReadyType::Read));
    ENVOY_CONN_LOG(debug, "remote early close", *this);
    // If half-close is enabled, this is never activated.
    // If half-close is disabled, there are two scenarios where this applies:
    //    1. During the closeInternal(_) call.
    //    2. When an early close is detected while the connection is read-disabled.
    // Both situations allow the connection to bypass the filter manager's status since there will
    // be data loss even in normal cases.
    closeSocket(ConnectionEvent::RemoteClose);
    return;
  }

  if (events & Event::FileReadyType::Write) {
    onWriteReady();
  }

  // It's possible for a write event callback to close the socket (which will cause fd_ to be -1).
  // In this case ignore read event processing.
  if (socket_->isOpen() && (events & Event::FileReadyType::Read)) {
    if (resetDrainRequested()) {
      discardResetDrainInput();
    } else {
      onReadReady();
    }
  }
}

void ConnectionImpl::onReadReady() {
  ENVOY_CONN_LOG(trace, "read ready. dispatch_buffered_data={}", *this,
                 static_cast<int>(dispatch_buffered_data_));
  const bool latched_dispatch_buffered_data = dispatch_buffered_data_;
  dispatch_buffered_data_ = false;

  ASSERT(!connecting_);

  // If it is closing through the filter manager, we either need to close the socket or go
  // through the close(), so we prevent further reading from the socket when we are waiting
  // for the connection close.
  if (enable_close_through_filter_manager_ && filter_manager_.pendingClose()) {
    return;
  }

  // We get here while read disabled in two ways.
  // 1) There was a call to setTransportSocketIsReadable(), for example if a raw buffer socket ceded
  //    due to shouldDrainReadBuffer(). In this case we defer the event until the socket is read
  //    enabled.
  // 2) The consumer of connection data called readDisable(true), and instead of reading from the
  //    socket we simply need to dispatch already read data.
  if (read_disable_count_ != 0) {
    // Do not clear transport_wants_read_ when returning early; the early return skips the transport
    // socket doRead call.
    if (latched_dispatch_buffered_data && filterChainWantsData()) {
      onRead(read_buffer_->length());
    }
    return;
  }

  // Clear transport_wants_read_ just before the call to doRead. This is the only way to ensure that
  // the transport socket read resumption happens as requested; onReadReady() returns early without
  // reading from the transport if the read buffer is above high watermark at the start of the
  // method.
  transport_wants_read_ = false;
  IoResult result = transport_socket_->doRead(*read_buffer_);
  uint64_t new_buffer_size = read_buffer_->length();
  updateReadBufferStats(result.bytes_processed_, new_buffer_size);

  // The socket is closed immediately when receiving RST.
  if (result.err_code_.has_value() &&
      result.err_code_ == Api::IoError::IoErrorCode::ConnectionReset) {
    ENVOY_CONN_LOG(trace, "read: rst close from peer", *this);
    setDetectedCloseType(StreamInfo::DetectedCloseType::RemoteReset);
    if (result.bytes_processed_ != 0) {
      onRead(new_buffer_size);
      // In some cases, the transport socket could read data along with an RST (Reset) flag.
      // We need to ensure this data is properly propagated to the terminal filter for proper
      // handling. For more details, see #29616 and #28817.
      closeThroughFilterManager(ConnectionCloseAction{ConnectionEvent::RemoteClose, true});
    } else {
      // Otherwise no data was read, and close the socket directly.
      closeSocket(Network::ConnectionEvent::RemoteClose);
    }
    return;
  }

  // If this connection doesn't have half-close semantics, translate end_stream into
  // a connection close.
  if ((!enable_half_close_ && result.end_stream_read_)) {
    result.end_stream_read_ = false;
    result.action_ = PostIoAction::Close;
  }

  read_end_stream_ |= result.end_stream_read_;
  if (result.bytes_processed_ != 0 || (result.end_stream_read_ && !read_end_stream_raised_) ||
      (latched_dispatch_buffered_data && read_buffer_->length() > 0)) {
    // Skip onRead if no bytes were processed unless we explicitly want to force onRead for
    // buffered data or raise end_stream for the first time. For instance, skip onRead if the
    // connection was closed without producing more data or if a peer close() woke the socket after
    // end_stream was already delivered from an earlier shutdown(SHUT_WR).
    onRead(new_buffer_size);
  }

  // When an in-process peer (e.g. user-space socket) fully closes, read() still returns a clean
  // EOF so transport sockets (RawBufferSocket, SslSocket) flush all payload bytes with
  // end_stream=true above. Once read_end_stream_ is reached, close the connection normally rather
  // than leaving a half-closed survivor leaking until idle timeout.
  const bool peer_fully_closed =
      read_end_stream_ && socket_->isOpen() && ioHandle().wasPeerFullyClosed();

  // The read callback may have already closed the connection.
  if (result.action_ == PostIoAction::Close || bothSidesHalfClosed() || peer_fully_closed) {
    ENVOY_CONN_LOG(debug, "remote close", *this);
    // This is the typical case where a socket read triggers a connection close.
    // When half-close is disabled, the action_ will be set to close.
    // When half-close is enabled, once both directions of the connection are closed,
    // we need to ensure that the read data is properly propagated to the terminal filter.
    closeThroughFilterManager(ConnectionCloseAction{ConnectionEvent::RemoteClose, true});
  }
}

std::optional<Connection::UnixDomainSocketPeerCredentials>
ConnectionImpl::unixSocketPeerCredentials() const {
  // TODO(snowp): Support non-linux platforms.
#ifndef SO_PEERCRED
  return std::nullopt;
#else
  struct ucred ucred;
  socklen_t ucred_size = sizeof(ucred);
  int rc = socket_->getSocketOption(SOL_SOCKET, SO_PEERCRED, &ucred, &ucred_size).return_value_;
  if (SOCKET_FAILURE(rc)) {
    return std::nullopt;
  }

  return {{ucred.pid, ucred.uid, ucred.gid}};
#endif
}

void ConnectionImpl::onWriteReady() {
  ENVOY_CONN_LOG(trace, "write ready", *this);

  if (connecting_) {
    int error;
    socklen_t error_size = sizeof(error);
    RELEASE_ASSERT(
        socket_->getSocketOption(SOL_SOCKET, SO_ERROR, &error, &error_size).return_value_ == 0, "");

    if (error == 0) {
      ENVOY_CONN_LOG_EVENT(debug, "connection_connected", "connected", *this);
      connecting_ = false;
      onConnected();
      // It's possible that we closed during the connect callback.
      if (state() != State::Open) {
        ENVOY_CONN_LOG_EVENT(debug, "connection_closed_callback", "close during connected callback",
                             *this);
        return;
      }
    } else {
      setFailureReason(absl::StrCat("delayed connect error: ", errorDetails(error)));
      ENVOY_CONN_LOG_EVENT(debug, "connection_error", "{}", *this, transportFailureReason());
      closeSocket(ConnectionEvent::RemoteClose);
      return;
    }
  }

  // A nested call, for example through flushWriteBuffer(), must not clear the outer call's flag.
  const bool outer_in_write_ready = in_write_ready_;
  in_write_ready_ = true;
  absl::Cleanup restore_in_write_ready = [this, outer_in_write_ready] {
    in_write_ready_ = outer_in_write_ready;
  };

  IoResult result =
      transport_socket_->doWrite(*write_buffer_, write_end_stream_ && !resetDrainRequested());
  ASSERT(!result.end_stream_read_); // The interface guarantees that only read operations set this.
  uint64_t new_buffer_size = write_buffer_->length();
  updateWriteBufferStats(result.bytes_processed_, new_buffer_size);

  // The socket is closed immediately when receiving RST.
  if (result.err_code_.has_value() &&
      result.err_code_ == Api::IoError::IoErrorCode::ConnectionReset) {
    // Discard anything in the buffer.
    ENVOY_CONN_LOG(debug, "write: rst close from peer.", *this);
    setDetectedCloseType(StreamInfo::DetectedCloseType::RemoteReset);
    closeSocket(ConnectionEvent::RemoteClose);
    return;
  }

  // NOTE: If the delayed_close_timer_ is set, it must only trigger after a delayed_close_timeout_
  // period of inactivity from the last write event. Therefore, the timer must be reset to its
  // original timeout value unless the socket is going to be closed as a result of the doWrite().

  if (result.action_ == PostIoAction::Close) {
    // It is possible (though unlikely) for the connection to have already been closed during the
    // write callback. This can happen if we manage to complete the SSL handshake in the write
    // callback, raise a connected event, and close the connection.
    if (resetDrainRequested() && socket_->isOpen()) {
      // A failed write other than ECONNRESET is recorded as a local reset. This includes a peer
      // reset after the peer's FIN, because Linux fails the write with EPIPE and transport sockets
      // do not report that as a reset.
      closeConnectionImmediately();
    } else {
      closeSocket(ConnectionEvent::RemoteClose);
    }
  } else if (drainingForReset()) {
    if (socket_->isOpen() && new_buffer_size == 0) {
      updateResetDrainFileEvents();
      checkResetDrain();
    }
  } else if ((inDelayedClose() && new_buffer_size == 0) ||
             (!resetWaitingForFilters() && bothSidesHalfClosed())) {
    ENVOY_CONN_LOG(debug, "write flush complete", *this);
    if (delayed_close_state_ == DelayedCloseState::CloseAfterFlushAndWait) {
      ASSERT(delayed_close_timer_ != nullptr && delayed_close_timer_->enabled());
      if (result.bytes_processed_ > 0) {
        delayed_close_timer_->enableTimer(delayed_close_timeout_);
      }
    } else {
      ASSERT(bothSidesHalfClosed() || delayed_close_state_ == DelayedCloseState::CloseAfterFlush);
      ENVOY_CONN_LOG(trace, "both sides are half closed or it is final close after flush state",
                     *this);
      if (delayed_close_state_ == DelayedCloseState::CloseAfterFlush) {
        // close() is already managed by the filter manager and delayed.
        // This is the final close.
        closeConnectionImmediately();
      } else if (bothSidesHalfClosed()) {
        // If half_close is enabled, the close should still go through the filter manager, since
        // the end_stream from read side is possible pending in the filter chain.
        closeThroughFilterManager(ConnectionCloseAction{ConnectionEvent::LocalClose, true});
      }
    }
  } else {
    ASSERT(result.action_ == PostIoAction::KeepOpen);
    ASSERT(!delayed_close_timer_ || delayed_close_timer_->enabled());
    if (delayed_close_timer_ != nullptr && !resetWaitingForFilters() &&
        result.bytes_processed_ > 0) {
      delayed_close_timer_->enableTimer(delayed_close_timeout_);
    }
    if (result.bytes_processed_ > 0) {
      auto it = bytes_sent_callbacks_.begin();
      while (it != bytes_sent_callbacks_.end()) {
        if ((*it)(result.bytes_processed_)) {
          // move to the next callback.
          it++;
        } else {
          // remove the current callback.
          it = bytes_sent_callbacks_.erase(it);
        }

        // If a callback closes the socket, stop iterating.
        if (!socket_->isOpen()) {
          return;
        }
      }
    }
  }
}

void ConnectionImpl::updateReadBufferStats(uint64_t num_read, uint64_t new_size) {
  if (!connection_stats_) {
    return;
  }

  ConnectionImplUtility::updateBufferStats(num_read, new_size, last_read_buffer_size_,
                                           connection_stats_->read_total_,
                                           connection_stats_->read_current_);
}

void ConnectionImpl::updateWriteBufferStats(uint64_t num_written, uint64_t new_size) {
  if (!connection_stats_) {
    return;
  }

  ConnectionImplUtility::updateBufferStats(num_written, new_size, last_write_buffer_size_,
                                           connection_stats_->write_total_,
                                           connection_stats_->write_current_);
}

bool ConnectionImpl::bothSidesHalfClosed() {
  // If the write_buffer_ is not empty, then the end_stream has not been sent to the transport
  // yet.
  return read_end_stream_ && write_end_stream_ && write_buffer_->length() == 0;
}

bool ConnectionImpl::setSocketOption(Network::SocketOptionName name, absl::Span<uint8_t> value) {
  Api::SysCallIntResult result =
      SocketOptionImpl::setSocketOption(*socket_, name, value.data(), value.size());
  if (result.return_value_ != 0) {
    return false;
  }

  // Only add a sockopt if it's added successfully.
  auto sockopt = std::make_shared<SocketOptionImpl>(
      name, absl::string_view(reinterpret_cast<const char*>(value.data()), value.size()));
  socket_->addOption(sockopt);

  return true;
}

absl::string_view ConnectionImpl::transportFailureReason() const {
  if (!failure_reason_.empty()) {
    return failure_reason_;
  }
  return transport_socket_->failureReason();
}

std::optional<std::chrono::milliseconds> ConnectionImpl::lastRoundTripTime() const {
  return socket_->lastRoundTripTime();
}

void ConnectionImpl::configureInitialCongestionWindow(uint64_t bandwidth_bits_per_sec,
                                                      std::chrono::microseconds rtt) {
  return transport_socket_->configureInitialCongestionWindow(bandwidth_bits_per_sec, rtt);
}

std::optional<uint64_t> ConnectionImpl::congestionWindowInBytes() const {
  return socket_->congestionWindowInBytes();
}

std::optional<uint64_t> ConnectionImpl::writeBufferLength() const {
  // Closing the socket discards whatever was left unwritten, so a closed connection reports
  // nothing rather than an empty buffer.
  if (!socket_->isOpen()) {
    return {};
  }
  return write_buffer_->length();
}

void ConnectionImpl::flushWriteBuffer() {
  if (state() == State::Open && write_buffer_->length() > 0) {
    onWriteReady();
  }
}

bool ConnectionImpl::startSecureTransport() {
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.flush_clear_text_before_secure_transport")) {
    const bool started = transport_socket_->startSecureTransport();
    // A later guard change must not flush bytes from an already-secure transport.
    if (started) {
      secure_transport_started_ = true;
    }
    return started;
  }

  // A pending immediate bind or connect error closes the connection on its next file event. Until
  // then the connection still reports open, and writing here would use the failed socket.
  if (state() != State::Open || immediate_error_event_ != ConnectionEvent::Connected) {
    ENVOY_CONN_LOG(debug,
                   "secure transport not started: the connection is not open or is about to close",
                   *this);
    return false;
  }

  // Bytes written before the switch belong to the clear-text phase. The connection only buffers a
  // write and sends it on a later event loop iteration, so bytes still buffered here would be
  // encrypted and sent after the handshake. Write them first, through the clear-text socket.
  if (!secure_transport_started_) {
    if (filter_manager_.writeFilterChainHoldsBytes()) {
      ENVOY_CONN_LOG(debug,
                     "secure transport not started: the write filter chain still holds clear-text "
                     "bytes",
                     *this);
      return false;
    }

    if (flushing_before_secure_transport_) {
      ENVOY_CONN_LOG(debug,
                     "secure transport not started: requested again by a callback run while the "
                     "clear-text bytes were being written",
                     *this);
      return false;
    }

    if (write_buffer_->length() > 0) {
      if (connecting_) {
        // Nothing can be written before the connect completes.
        ENVOY_CONN_LOG(debug,
                       "secure transport not started: {} clear-text bytes are buffered while the "
                       "connection is still connecting",
                       *this, write_buffer_->length());
        return false;
      }
      if (in_write_ready_) {
        // Writing here would re-enter onWriteReady() while a write on this connection is still in
        // progress.
        ENVOY_CONN_LOG(debug,
                       "secure transport not started: {} clear-text bytes are buffered and the "
                       "request came from a callback run by a write on this connection",
                       *this, write_buffer_->length());
        return false;
      }

      flushing_before_secure_transport_ = true;
      flushWriteBuffer();
      flushing_before_secure_transport_ = false;

      if (state() != State::Open) {
        ENVOY_CONN_LOG(debug,
                       "secure transport not started: the connection closed while its clear-text "
                       "bytes were written",
                       *this);
        return false;
      }
      if (write_buffer_->length() > 0) {
        ENVOY_CONN_LOG(debug,
                       "secure transport not started: {} clear-text bytes are still buffered",
                       *this, write_buffer_->length());
        return false;
      }
    }
  }

  if (!transport_socket_->startSecureTransport()) {
    ENVOY_CONN_LOG(debug, "secure transport not started by the transport socket", *this);
    return false;
  }
  secure_transport_started_ = true;
  return true;
}

void ConnectionImpl::dumpState(std::ostream& os, int indent_level) const {
  const char* spaces = spacesForLevel(indent_level);
  os << spaces << "ConnectionImpl " << this << DUMP_MEMBER(connecting_) << DUMP_MEMBER(bind_error_)
     << DUMP_MEMBER(state()) << DUMP_MEMBER(read_buffer_limit_) << DUMP_MEMBER(in_write_ready_)
     << DUMP_MEMBER(flushing_before_secure_transport_) << DUMP_MEMBER(secure_transport_started_)
     << DUMP_MEMBER(write_buffer_->length()) << "\n";

  DUMP_DETAILS(socket_);
}

ServerConnectionImpl::ServerConnectionImpl(Event::Dispatcher& dispatcher,
                                           ConnectionSocketPtr&& socket,
                                           TransportSocketPtr&& transport_socket,
                                           StreamInfo::StreamInfo& stream_info)
    : ConnectionImpl(dispatcher, std::move(socket), std::move(transport_socket), stream_info,
                     true) {}

void ServerConnectionImpl::setTransportSocketConnectTimeout(std::chrono::milliseconds timeout,
                                                            Stats::Counter& timeout_stat) {
  if (!transport_connect_pending_) {
    return;
  }

  transport_socket_timeout_stat_ = &timeout_stat;
  if (transport_socket_connect_timer_ == nullptr) {
    transport_socket_connect_timer_ =
        dispatcher_.createScaledTimer(Event::ScaledTimerType::TransportSocketConnectTimeout,
                                      [this] { onTransportSocketConnectTimeout(); });
  }
  transport_socket_connect_timer_->enableTimer(timeout);
}

void ServerConnectionImpl::raiseEvent(ConnectionEvent event) {
  switch (event) {
  case ConnectionEvent::ConnectedZeroRtt:
    // The transport socket is still connecting, so skip changing connect state.
    break;
  case ConnectionEvent::Connected:
  case ConnectionEvent::RemoteClose:
  case ConnectionEvent::LocalClose:
    transport_connect_pending_ = false;
    transport_socket_connect_timer_.reset();
  }
  ConnectionImpl::raiseEvent(event);
}
bool ServerConnectionImpl::initializeReadFilters() {
  bool initialized = ConnectionImpl::initializeReadFilters();
  if (initialized && state() == State::Open) {
    // Server connection starts as connected, and we must explicitly signal to
    // the downstream transport socket that the underlying socket is connected.
    // We delay this step until after the filters are initialized and can
    // receive the connection events.
    // A filter may close the connection during onNewConnection() (e.g. circuit
    // breaker overflow), in which case the state is no longer Open and we must
    // skip signaling onConnected to the transport socket.
    onConnected();
  }
  return initialized;
}

void ServerConnectionImpl::onTransportSocketConnectTimeout() {
  stream_info_.setConnectionTerminationDetails(kTransportSocketConnectTimeoutTerminationDetails);
  closeConnectionImmediatelyWithDetails(
      StreamInfo::LocalCloseReasons::get().TransportSocketTimeout);
  transport_socket_timeout_stat_->inc();
  setFailureReason("connect timeout");
}

ClientConnectionImpl::ClientConnectionImpl(
    Event::Dispatcher& dispatcher, const Address::InstanceConstSharedPtr& remote_address,
    const Network::Address::InstanceConstSharedPtr& source_address,
    Network::TransportSocketPtr&& transport_socket,
    const Network::ConnectionSocket::OptionsSharedPtr& options,
    const Network::TransportSocketOptionsConstSharedPtr& transport_options)
    : ClientConnectionImpl(dispatcher, std::make_unique<ClientSocketImpl>(remote_address, options),
                           source_address, std::move(transport_socket), options,
                           transport_options) {}

ClientConnectionImpl::ClientConnectionImpl(
    Event::Dispatcher& dispatcher, std::unique_ptr<ConnectionSocket> socket,
    const Address::InstanceConstSharedPtr& source_address,
    Network::TransportSocketPtr&& transport_socket,
    const Network::ConnectionSocket::OptionsSharedPtr& options,
    const Network::TransportSocketOptionsConstSharedPtr& transport_options)
    : ConnectionImpl(dispatcher, std::move(socket), std::move(transport_socket), stream_info_,
                     false),
      stream_info_(dispatcher_.timeSource(), socket_->connectionInfoProviderSharedPtr(),
                   StreamInfo::FilterState::LifeSpan::Connection) {
  stream_info_.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());

  if (!socket_->isOpen()) {
    setFailureReason("socket creation failure");
    socket_creation_failure_close_pending_ = true;
    alive_guard_ = std::make_shared<bool>(true);
    // Set up the dispatcher to "close" the connection on the next loop after
    // the owner has a chance to add callbacks.
    dispatcher_.post([this, weak_alive = std::weak_ptr<bool>(alive_guard_)]() {
      if (!weak_alive.expired() && socket_creation_failure_close_pending_) {
        socket_creation_failure_close_pending_ = false;
        connecting_ = false;
        raiseEvent(ConnectionEvent::LocalClose);
      }
    });
    return;
  }

  if (transport_options) {
    for (const auto& object : transport_options->downstreamSharedFilterStateObjects()) {
      // This does not throw as all objects are distinctly named and the stream info is empty.
      stream_info_.filterState()->setData(object.name_, object.data_,
                                          StreamInfo::FilterState::LifeSpan::Connection,
                                          object.stream_sharing_);
    }
  }

  // There are no meaningful socket options or source address semantics for
  // non-IP sockets, so skip.
  if (socket_->connectionInfoProviderSharedPtr()->remoteAddress()->ip() == nullptr) {
    return;
  }
  if (!Network::Socket::applyOptions(options, *socket_,
                                     envoy::config::core::v3::SocketOption::STATE_PREBIND)) {
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.client_connection_skip_connect_after_local_error")) {
      setFailureReason("failed to apply pre-bind socket options");
      ENVOY_LOG_MISC(debug, failureReason());
    }
    // Set a special error state to ensure asynchronous close to give the owner of the
    // ConnectionImpl a chance to add callbacks and detect the "disconnect".
    immediate_error_event_ = ConnectionEvent::LocalClose;
    // Trigger a write event to close this connection out-of-band.
    ioHandle().activateFileEvents(Event::FileReadyType::Write);
    return;
  }

  const Network::Address::InstanceConstSharedPtr* source = &source_address;

  if (socket_->connectionInfoProvider().localAddress()) {
    source = &socket_->connectionInfoProvider().localAddress();
  }

  if (*source != nullptr) {
    Api::SysCallIntResult result = socket_->bind(*source);
    if (result.return_value_ < 0) {
      setFailureReason(absl::StrCat("failed to bind to ", source->get()->asString(), ": ",
                                    errorDetails(result.errno_)));
      ENVOY_LOG_MISC(debug, failureReason());
      bind_error_ = true;
      // Set a special error state to ensure asynchronous close to give the owner of the
      // ConnectionImpl a chance to add callbacks and detect the "disconnect".
      immediate_error_event_ = ConnectionEvent::LocalClose;

      // Trigger a write event to close this connection out-of-band.
      ioHandle().activateFileEvents(Event::FileReadyType::Write);
    }
  }
}

ClientConnectionImpl::~ClientConnectionImpl() {
  // Ensure that connection is closed and the access log is written before the StreamInfo is
  // destroyed. We need to write the access log here because the StreamInfo is owned by this class,
  // and will be destroyed before the base class destructor runs.
  close(ConnectionCloseType::NoFlush);
  ensureAccessLogWritten();
}

void ClientConnectionImpl::connect() {
  // A failed pre-bind socket option or bind has already scheduled the close. Connecting anyway
  // would reach the remote host from a source address the kernel picks.
  if (immediate_error_event_ == ConnectionEvent::LocalClose &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.client_connection_skip_connect_after_local_error")) {
    ENVOY_CONN_LOG_EVENT(debug, "client_connection_skip_connect",
                         "not connecting to {} after a local error", *this,
                         socket_->connectionInfoProvider().remoteAddress()->asString());
    // Connecting is what records the local address, and callers read it before the close, for
    // example to write a PROXY protocol header. The socket is not bound, so it has the any address.
    if (socket_->connectionInfoProvider().localAddress() == nullptr) {
      socket_->connectionInfoProvider().setLocalAddress(
          socket_->connectionInfoProvider().remoteAddress()->ip()->version() ==
                  Address::IpVersion::v4
              ? Utility::getIpv4AnyAddress()
              : Utility::getIpv6AnyAddress());
    }
    return;
  }
  ENVOY_CONN_LOG_EVENT(debug, "client_connection", "connecting to {}", *this,
                       socket_->connectionInfoProvider().remoteAddress()->asString());
  if (!socket_->isOpen()) {
    return;
  }
  const Api::SysCallIntResult result = transport_socket_->connect(*socket_);
  stream_info_.upstreamInfo()->upstreamTiming().onUpstreamConnectStart(dispatcher_.timeSource());
  if (result.return_value_ == 0) {
    // write will become ready.
    ASSERT(connecting_);
    return;
  }

  ASSERT(SOCKET_FAILURE(result.return_value_));
#ifdef WIN32
  // winsock2 connect returns EWOULDBLOCK if the socket is non-blocking and the connection
  // cannot be completed immediately. We do not check for `EINPROGRESS` as that error is for
  // blocking operations.
  if (result.errno_ == SOCKET_ERROR_AGAIN) {
#else
  if (result.errno_ == SOCKET_ERROR_IN_PROGRESS) {
#endif
    ASSERT(connecting_);
    ENVOY_CONN_LOG_EVENT(debug, "connection_in_progress", "connection in progress", *this);
  } else {
    immediate_error_event_ = ConnectionEvent::RemoteClose;
    connecting_ = false;
    setFailureReason(absl::StrCat(
        "immediate connect error: ", errorDetails(result.errno_),
        "|remote address:", socket_->connectionInfoProvider().remoteAddress()->asString()));
    ENVOY_CONN_LOG_EVENT(debug, "connection_immediate_error", "{}", *this, failureReason());

    // Trigger a write event. This is needed on macOS and seems harmless on Linux.
    ioHandle().activateFileEvents(Event::FileReadyType::Write);
  }
}

void ClientConnectionImpl::onConnected() {
  stream_info_.upstreamInfo()->upstreamTiming().onUpstreamConnectComplete(dispatcher_.timeSource());
  // There are no meaningful socket source address semantics for non-IP sockets, so skip.
  if (socket_->connectionInfoProviderSharedPtr()->remoteAddress()->ip()) {
    socket_->connectionInfoProvider().maybeSetInterfaceName(ioHandle());
    const auto maybe_interface_name = socket_->connectionInfoProvider().interfaceName();
    if (maybe_interface_name.has_value()) {
      ENVOY_CONN_LOG_EVENT(debug, "conn_interface", "connected on local interface '{}'", *this,
                           maybe_interface_name.value());
    }
  }
  ConnectionImpl::onConnected();
}

} // namespace Network
} // namespace Envoy
