#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/scope_tracker.h"
#include "envoy/network/transport_socket.h"

#include "source/common/buffer/watermark_buffer.h"
#include "source/common/event/libevent.h"
#include "source/common/network/connection_impl_base.h"
#include "source/common/stream_info/stream_info_impl.h"

namespace Envoy {
class RandomPauseFilter;
class TestPauseFilter;

namespace Network {

class MultiConnectionBaseImpl;

/**
 * Utility functions for the connection implementation.
 */
class ConnectionImplUtility {
public:
  /**
   * Update the buffer stats for a connection.
   * @param delta supplies the data read/written.
   * @param new_total supplies the final total buffer size.
   * @param previous_total supplies the previous final total buffer size. previous_total will be
   *        updated to new_total when the call is complete.
   * @param stat_total supplies the counter to increment with the delta.
   * @param stat_current supplies the gauge that should be updated with the delta of previous_total
   *        and new_total.
   */
  static void updateBufferStats(uint64_t delta, uint64_t new_total, uint64_t& previous_total,
                                Stats::Counter& stat_total, Stats::Gauge& stat_current);
};

/**
 * Implementation of Network::Connection, Network::FilterManagerConnection and
 * Envoy::ScopeTrackedObject.
 */
class ConnectionImpl : public ConnectionImplBase, public TransportSocketCallbacks {
public:
  ConnectionImpl(Event::Dispatcher& dispatcher, ConnectionSocketPtr&& socket,
                 TransportSocketPtr&& transport_socket, StreamInfo::StreamInfo& stream_info,
                 bool connected);

  ~ConnectionImpl() override;

  // Network::FilterManager
  void addWriteFilter(WriteFilterSharedPtr filter) override;
  void addFilter(FilterSharedPtr filter) override;
  void addReadFilter(ReadFilterSharedPtr filter) override;
  void removeReadFilter(ReadFilterSharedPtr filter) override;
  bool initializeReadFilters() override;
  void addAccessLogHandler(AccessLog::InstanceSharedPtr handler) override;

  const ConnectionSocketPtr& getSocket() const override { return socket_; }

  // Network::Connection
  void addBytesSentCallback(BytesSentCb cb) override;
  void enableHalfClose(bool enabled) override;
  bool isHalfCloseEnabled() const override { return enable_half_close_; }
  void close(ConnectionCloseType type) final;
  bool closeWithFlushThenReset(std::chrono::milliseconds timeout) final;
  void close(ConnectionCloseType type, absl::string_view details) override {
    if (!details.empty()) {
      setLocalCloseReason(details);
    }
    close(type);
  }

  std::string nextProtocol() const override { return transport_socket_->protocol(); }
  void noDelay(bool enable) override;
  ReadDisableStatus readDisable(bool disable) override;
  void detectEarlyCloseWhenReadDisabled(bool value) override { detect_early_close_ = value; }
  bool readEnabled() const override;
  ConnectionInfoSetter& connectionInfoSetter() override {
    return socket_->connectionInfoProvider();
  }
  const ConnectionInfoProvider& connectionInfoProvider() const override {
    return socket_->connectionInfoProvider();
  }
  ConnectionInfoProviderSharedPtr connectionInfoProviderSharedPtr() const override {
    return socket_->connectionInfoProviderSharedPtr();
  }
  std::optional<UnixDomainSocketPeerCredentials> unixSocketPeerCredentials() const override;
  Ssl::ConnectionInfoConstSharedPtr ssl() const override {
    // SSL info may be overwritten by a filter in the provider.
    return socket_->connectionInfoProvider().sslConnection();
  }
  State state() const override;
  bool connecting() const override {
    ENVOY_CONN_LOG_EVENT(debug, "connection_connecting_state", "current connecting state: {}",
                         *this, connecting_);
    return connecting_;
  }
  void write(Buffer::Instance& data, bool end_stream) override;
  void setBufferLimits(uint32_t limit) override;
  void setBufferHighWatermarkTimeout(std::chrono::milliseconds timeout) override;
  uint32_t bufferLimit() const override { return read_buffer_limit_; }
  bool aboveHighWatermark() const override { return above_high_watermark_count_ > 0; }
  const ConnectionSocket::OptionsSharedPtr& socketOptions() const override {
    return socket_->options();
  }
  bool setSocketOption(Network::SocketOptionName name, absl::Span<uint8_t> value) override;
  absl::string_view requestedServerName() const override { return socket_->requestedServerName(); }
  StreamInfo::StreamInfo& streamInfo() override { return stream_info_; }
  const StreamInfo::StreamInfo& streamInfo() const override { return stream_info_; }
  absl::string_view transportFailureReason() const override;
  bool startSecureTransport() override;
  std::optional<std::chrono::milliseconds> lastRoundTripTime() const override;
  void configureInitialCongestionWindow(uint64_t bandwidth_bits_per_sec,
                                        std::chrono::microseconds rtt) override;
  std::optional<uint64_t> congestionWindowInBytes() const override;
  std::optional<uint64_t> writeBufferLength() const override;

  // Network::FilterManagerConnection
  void rawWrite(Buffer::Instance& data, bool end_stream) override;
  void closeConnection(ConnectionCloseAction close_action) override;

  // Network::ReadBufferSource
  StreamBuffer getReadBuffer() override { return {*read_buffer_, read_end_stream_}; }
  // Network::WriteBufferSource
  StreamBuffer getWriteBuffer() override {
    return {*current_write_buffer_, current_write_end_stream_};
  }

  // Network::TransportSocketCallbacks
  IoHandle& ioHandle() final { return socket_->ioHandle(); }
  const IoHandle& ioHandle() const override { return socket_->ioHandle(); }
  Connection& connection() override { return *this; }
  void raiseEvent(ConnectionEvent event) override;
  // Should the read buffer be drained?
  bool shouldDrainReadBuffer() override {
    return resetDrainRequested() ||
           (read_buffer_limit_ > 0 && read_buffer_->length() >= read_buffer_limit_);
  }
  // Mark read buffer ready to read in the event loop. This is used when yielding following
  // shouldDrainReadBuffer().
  // TODO(htuch): While this is the basis for also yielding to other connections to provide some
  // fair sharing of CPU resources, the underlying event loop does not make any fairness guarantees.
  // Reconsider how to make fairness happen.
  void setTransportSocketIsReadable() override;
  void flushWriteBuffer() override;
  TransportSocketPtr& transportSocket() { return transport_socket_; }

  // Obtain global next connection ID. This should only be used in tests.
  static uint64_t nextGlobalIdForTest() { return next_global_id_; }

  // ScopeTrackedObject
  void dumpState(std::ostream& os, int indent_level) const override;

  StreamInfo::DetectedCloseType detectedCloseType() const override { return detected_close_type_; }

protected:
  // Indicates if the access log has been written. This is used to ensure that the access log is
  // written exactly once, even if close() is called multiple times.
  bool access_log_written_{false};

  // Write access log if it hasn't been written yet.
  void ensureAccessLogWritten();

  // A convenience function which returns true if
  // 1) The read disable count is zero or
  // 2) The read disable count is one due to the read buffer being overrun.
  // In either case the filter chain would like to process data from the read buffer or transport
  // socket. If the read count is greater than one, or equal to one when the buffer is not overrun,
  // then the filter chain has called readDisable, and does not want additional data.
  bool filterChainWantsData();

  // Network::ConnectionImplBase
  void closeConnectionImmediately() final;
  void closeThroughFilterManager(ConnectionCloseAction close_action);

  void closeSocket(ConnectionEvent close_type);

  void onReadBufferLowWatermark();
  void onReadBufferHighWatermark();
  void onWriteBufferLowWatermark();
  void onWriteBufferHighWatermark();

  // This is called when the underlying socket is connected, not when the
  // connected event is raised.
  virtual void onConnected();

  void setFailureReason(absl::string_view failure_reason);
  const std::string& failureReason() const { return failure_reason_; }

  // Set the detected close type for this connection.
  virtual void setDetectedCloseType(StreamInfo::DetectedCloseType close_type);

  TransportSocketPtr transport_socket_;
  ConnectionSocketPtr socket_;
  StreamInfo::StreamInfo& stream_info_;
  FilterManagerImpl filter_manager_;

  // This must be a WatermarkBuffer, but as it is created by a factory the ConnectionImpl only has
  // a generic pointer.
  // It MUST be defined after the filter_manager_ as some filters may have callbacks that
  // write_buffer_ invokes during its clean up.
  // This buffer is always allocated, never nullptr.
  Buffer::InstancePtr write_buffer_;
  // Ensure that if the consumer of the data from this connection isn't
  // consuming, that the connection eventually stops reading from the wire.
  // This buffer is always allocated, never nullptr.
  Buffer::InstancePtr read_buffer_;
  uint32_t read_buffer_limit_ = 0;
  bool connecting_{false};
  ConnectionEvent immediate_error_event_{ConnectionEvent::Connected};
  bool bind_error_{false};
  bool socket_creation_failure_close_pending_{false};

private:
  friend class MultiConnectionBaseImpl;
  friend class Envoy::RandomPauseFilter;
  friend class Envoy::TestPauseFilter;

  void onFileEvent(uint32_t events);
  void onRead(uint64_t read_buffer_size);
  void onReadReady();
  void onWriteReady();
  void updateReadBufferStats(uint64_t num_read, uint64_t new_size);
  void updateWriteBufferStats(uint64_t num_written, uint64_t new_size);

  // Write data to the connection bypassing filter chain (optionally).
  void write(Buffer::Instance& data, bool end_stream, bool through_filter_chain);

  // Returns true iff end of stream has been both written and read.
  bool bothSidesHalfClosed();

  void closeInternal(ConnectionCloseType type);
  void startResetDrain();
  bool resetWaitingForFilters() const {
    return delayed_close_state_ == DelayedCloseState::ResetWaitingForFilters;
  }
  bool resetDrainRequested() const { return resetWaitingForFilters() || drainingForReset(); }
  void checkResetDrain();
  void scheduleResetDrainPoll();
  void onResetDrainTimeout();
  void discardResetDrainInput();
  void updateResetDrainFileEvents();
  bool drainingForReset() const {
    return delayed_close_state_ == DelayedCloseState::ResetAfterFlush;
  }

  void onBufferHighWatermarkTimeout();
  void scheduleBufferHighWatermarkTimeout();
  void maybeCancelBufferHighWatermarkTimeout();

  static std::atomic<uint64_t> next_global_id_;

  std::list<BytesSentCb> bytes_sent_callbacks_;
  // Should be set with setFailureReason.
  std::string failure_reason_;
  // Tracks the number of times reads have been disabled. If N different components call
  // readDisabled(true) this allows the connection to only resume reads when readDisabled(false)
  // has been called N times.
  uint64_t last_read_buffer_size_{};
  uint64_t last_write_buffer_size_{};
  Buffer::Instance* current_write_buffer_{};
  uint32_t read_disable_count_{0};
  StreamInfo::DetectedCloseType detected_close_type_{StreamInfo::DetectedCloseType::Normal};
  std::chrono::milliseconds buffer_high_watermark_timeout_{};
  Event::TimerPtr buffer_high_watermark_timer_{nullptr};
  Event::TimerPtr reset_drain_poll_timer_;
  std::chrono::milliseconds reset_drain_poll_interval_{10};
  bool detect_early_close_ : 1 = true;
  bool enable_half_close_ : 1 = false;
  bool read_end_stream_raised_ : 1 = false;
  bool read_end_stream_ : 1 = false;
  bool write_end_stream_ : 1 = false;
  bool current_write_end_stream_ : 1 = false;
  bool dispatch_buffered_data_ : 1 = false;
  // True if the most recent call to the transport socket's doRead method invoked
  // setTransportSocketIsReadable to schedule read resumption after yielding due to
  // shouldDrainReadBuffer(). When true, readDisable must schedule read resumption when
  // read_disable_count_ == 0 to ensure that read resumption happens when remaining bytes are held
  // in transport socket internal buffers.
  bool transport_wants_read_ : 1 = false;
  bool enable_close_through_filter_manager_ : 1;
  // True while onWriteReady() writes to the transport socket and runs the callbacks that the write
  // raises.
  bool in_write_ready_ : 1 = false;
  // True while startSecureTransport() writes the buffered clear-text bytes.
  bool flushing_before_secure_transport_ : 1 = false;
  bool secure_transport_started_ : 1 = false;
};

class ServerConnectionImpl : public ConnectionImpl, virtual public ServerConnection {
public:
  ServerConnectionImpl(Event::Dispatcher& dispatcher, ConnectionSocketPtr&& socket,
                       TransportSocketPtr&& transport_socket, StreamInfo::StreamInfo& stream_info);

  // ServerConnection impl
  void setTransportSocketConnectTimeout(std::chrono::milliseconds timeout,
                                        Stats::Counter& timeout_stat) override;
  void raiseEvent(ConnectionEvent event) override;
  bool initializeReadFilters() override;

  void setLocalCloseReason(absl::string_view reason) override {
    ConnectionImpl::setLocalCloseReason(reason);
    stream_info_.setDownstreamLocalCloseReason(reason);
  }

  void setDetectedCloseType(StreamInfo::DetectedCloseType close_type) override {
    ConnectionImpl::setDetectedCloseType(close_type);
    stream_info_.setDownstreamDetectedCloseType(close_type);
  }

private:
  void onTransportSocketConnectTimeout();

  bool transport_connect_pending_{true};
  // Implements a timeout for the transport socket signaling connection. The timer is enabled by a
  // call to setTransportSocketConnectTimeout and is reset when the connection is established.
  Event::TimerPtr transport_socket_connect_timer_;
  Stats::Counter* transport_socket_timeout_stat_;
};

/**
 * libevent implementation of Network::ClientConnection.
 */
class ClientConnectionImpl : public ConnectionImpl, virtual public ClientConnection {
public:
  ClientConnectionImpl(Event::Dispatcher& dispatcher,
                       const Address::InstanceConstSharedPtr& remote_address,
                       const Address::InstanceConstSharedPtr& source_address,
                       Network::TransportSocketPtr&& transport_socket,
                       const Network::ConnectionSocket::OptionsSharedPtr& options,
                       const Network::TransportSocketOptionsConstSharedPtr& transport_options);

  ClientConnectionImpl(Event::Dispatcher& dispatcher, std::unique_ptr<ConnectionSocket> socket,
                       const Address::InstanceConstSharedPtr& source_address,
                       Network::TransportSocketPtr&& transport_socket,
                       const Network::ConnectionSocket::OptionsSharedPtr& options,
                       const Network::TransportSocketOptionsConstSharedPtr& transport_options);

  ~ClientConnectionImpl() override;

  // Network::ClientConnection
  void connect() override;

protected:
  void setDetectedCloseType(StreamInfo::DetectedCloseType close_type) override {
    ConnectionImpl::setDetectedCloseType(close_type);
    if (stream_info_.upstreamInfo() != nullptr) {
      stream_info_.upstreamInfo()->setUpstreamDetectedCloseType(close_type);
    }
  }

  void setLocalCloseReason(absl::string_view reason) override {
    ConnectionImpl::setLocalCloseReason(reason);
    if (stream_info_.upstreamInfo() != nullptr) {
      stream_info_.upstreamInfo()->setUpstreamLocalCloseReason(reason);
    }
  }

private:
  void onConnected() override;

  StreamInfo::StreamInfoImpl stream_info_;
  // Non-null only when socket creation fails and a deferred close callback is posted.
  std::shared_ptr<bool> alive_guard_;
};

} // namespace Network
} // namespace Envoy
