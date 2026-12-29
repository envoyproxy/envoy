#pragma once

#include <memory>
#include <string>

#include "envoy/buffer/buffer.h"
#include "envoy/network/io_handle.h"
#include "envoy/network/socket.h"

#include "source/common/common/logger.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/rping_interceptor.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// Forward declarations.
class DownstreamSocketThreadLocal;
class ReverseConnectionIOHandle;

/**
 * Custom IoHandle for downstream reverse connections that owns a ConnectionSocket.
 * This class is used internally by ReverseConnectionIOHandle to manage the lifecycle
 * of accepted downstream connections.
 */
class DownstreamReverseConnectionIOHandle : public RpingInterceptor {
public:
  /**
   * Constructor that takes ownership of the socket and stores parent pointer, connection key, and
   * the initiator's per-connection identifier (retained so it can be reported at close time, when
   * the originating connection object is already gone). ``residual_bytes`` holds any bytes the
   * responder coalesced with the handshake response, to serve before the socket, and is null when
   * nothing was coalesced.
   */
  DownstreamReverseConnectionIOHandle(Network::ConnectionSocketPtr socket,
                                      ReverseConnectionIOHandle* parent,
                                      const std::string& connection_key, uint64_t connection_id,
                                      Buffer::InstancePtr residual_bytes = nullptr);

  ~DownstreamReverseConnectionIOHandle() override;

  // Network::IoHandle overrides.
  // Serve handshake residual bytes before the socket, then defer to the RPING interceptor.
  Api::IoCallUint64Result read(Buffer::Instance& buffer,
                               std::optional<uint64_t> max_length) override;
  Api::IoCallUint64Result readv(uint64_t max_length, Buffer::RawSlice* slices,
                                uint64_t num_slice) override;
  // Residual bytes do not make the socket readable, so signal them to the reader as a read event.
  void initializeFileEvent(Event::Dispatcher& dispatcher, Event::FileReadyCb cb,
                           Event::FileTriggerType trigger, uint32_t events) override;
  void enableFileEvents(uint32_t events) override;
  Api::IoCallUint64Result close() override;
  Api::SysCallIntResult shutdown(int how) override;

  // RPING Interceptor overrides.
  // Send the RPING response from here.
  void onPingMessage() override;

  /**
   * Get the owned socket for read-only access.
   */
  const Network::ConnectionSocket& getSocket() const { return *owned_socket_; }

  /**
   * Key the parent IOHandle uses to track this tunnel (the per-connection reverse tunnel UUID).
   * Passed to the parent on drain/close so it can drop the tunnel from tracking and dial a
   * replacement.
   */
  const std::string& connectionKey() const { return connection_key_; }

  /**
   * Remember that the parent listener stopped accepting during teardown. A drain on a running
   * listener only stops tunnel initiation and does not set this flag.
   */
  void onListenerStopped() { listener_stopped_ = true; }
  bool listenerStopped() const { return listener_stopped_; }

  // Whether the parent can still dial a replacement, including during an in-place update.
  bool canInitiateConnections() const;

  /**
   * Called by the parent ReverseConnectionIOHandle when it is destroyed, so a surviving tunnel
   * clears its back-pointer instead of retaining a dangling parent pointer.
   */
  void detachParent() {
    onListenerStopped();
    parent_ = nullptr;
  }

  /**
   * Notify the parent that this tunnel has begun draining so it can drop the key from tracking
   * and dial a replacement. No-op if the parent has already been torn down (detachParent).
   * Forwards connection_key_ and connection_id_ so the parent's access log can correlate the
   * drain event with the later connection_closed event.
   */
  void markTunnelDrainingAndDialReplacement();

  /**
   * @return the parent's source identifiers cached at construction, used as the
   * /reverse_tunnel/tunnels admin key. Safe to call after detachParent().
   */
  std::string connectionInfo() const;

  /**
   * Propagate the reverse tunnel's connection key into the accepted listener socket's filter
   * state so downstream filters and access logs can correlate the accepted connection with the
   * initiator's reverse connection ID.
   */
  void mergeStateInto(envoy::config::core::v3::Metadata& metadata,
                      StreamInfo::FilterState& filter_state) override;

private:
  void activateReadForResidual(uint32_t events);

  // The socket that this IOHandle owns and manages lifetime for.
  Network::ConnectionSocketPtr owned_socket_;
  // Pointer to parent ReverseConnectionIOHandle for connection lifecycle management.
  ReverseConnectionIOHandle* parent_;
  bool listener_stopped_{false};
  // Connection key for tracking this specific connection.
  std::string connection_key_;
  // The initiator's per-connection identifier, reported to the parent on close.
  uint64_t connection_id_;
  // Bytes the responder coalesced with the handshake response, served before the socket. Null once
  // nothing is left to replay.
  Buffer::InstancePtr residual_bytes_;
  // Cached parent source identifiers ("<node>:<cluster>:<tenant>"), safe after detachParent().
  std::string connection_info_;
  // Weak reference to the worker-local registry where this handle registered at construction,
  // ensuring unregistration in the destructor even if detachParent() cleared parent_.
  std::weak_ptr<DownstreamSocketThreadLocal> local_registry_;
};

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
