#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/rc_connection_wrapper.h"

#include <optional>

#include "envoy/network/address.h"
#include "envoy/network/connection.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// RCConnectionWrapper constructor implementation
RCConnectionWrapper::RCConnectionWrapper(ReverseConnectionIOHandle& parent,
                                         Network::ClientConnectionPtr connection,
                                         Upstream::HostDescriptionConstSharedPtr host,
                                         const std::string& cluster_name,
                                         std::string reverse_connection_id)
    : parent_(parent), connection_(std::move(connection)), host_(std::move(host)),
      cluster_name_(cluster_name), reverse_connection_id_(std::move(reverse_connection_id)) {
  ENVOY_LOG(debug, "RCConnectionWrapper: created for reverse connections");
}

// RCConnectionWrapper destructor implementation.
RCConnectionWrapper::~RCConnectionWrapper() {
  ENVOY_LOG(debug, "RCConnectionWrapper destructor called");
  if (!shutdown_called_) {
    this->shutdown();
  }
}

void RCConnectionWrapper::onEvent(Network::ConnectionEvent event) {
  // Any close before the handshake completes is terminal for this attempt. A successful handshake
  // removes these callbacks, so a close seen here always means the peer or local stack dropped the
  // connection first.
  if (event != Network::ConnectionEvent::RemoteClose &&
      event != Network::ConnectionEvent::LocalClose) {
    return;
  }
  finishAttempt(HandshakeOutcome::failure("Connection closed"), true, std::nullopt);
}

Network::FilterStatus SimpleConnReadFilter::onData(Buffer::Instance& buffer, bool) {
  if (parent_ != nullptr) {
    parent_->onHandshakeData(buffer);
  }
  return Network::FilterStatus::StopIteration;
}

void RCConnectionWrapper::connect(const std::string& src_tenant_id,
                                  const std::string& src_cluster_id, const std::string& src_node_id,
                                  std::optional<int64_t> initiation_time_ms) {
  src_tenant_id_ = src_tenant_id;
  src_cluster_id_ = src_cluster_id;
  src_node_id_ = src_node_id;

  // Register connection callbacks.
  ENVOY_LOG(debug, "RCConnectionWrapper: connection: {}, adding connection callbacks",
            connection_->id());
  connection_->addConnectionCallbacks(*this);
  connection_->connect();
  if (handshake_terminal_) {
    return;
  }

  ENVOY_LOG(debug,
            "RCConnectionWrapper: connection: {}, sending reverse connection creation "
            "request through HTTP",
            connection_->id());

  const InitiatorHandshakeConfigurator* configurator = parent_.handshakeConfigurator();
  if (configurator == nullptr) {
    IS_ENVOY_BUG("reverse_tunnel: socket config carries no handshake configurator");
    return finishAttempt(HandshakeOutcome::failure("No handshake configurator"), true,
                         std::nullopt);
  }

  // Feed every read into the handshake until it completes or is cancelled.
  connection_->addReadFilter(read_filter_);

  handshake_ = configurator->createHandshake(*this);
  HandshakeOutcome start_outcome = handshake_->start(initiation_time_ms);
  if (!start_outcome.accepted) {
    return finishAttempt(start_outcome, true, std::nullopt);
  }

  // Arm the handshake response deadline so a peer that completes TCP and TLS but never answers
  // cannot hold the attempt open forever.
  handshake_timer_ = connection_->dispatcher().createTimer([this]() { onHandshakeTimeout(); });
  handshake_timer_->enableTimer(parent_.handshakeTimeout());
}

void RCConnectionWrapper::onHandshakeTimeout() {
  ENVOY_LOG(debug, "RCConnectionWrapper: connection {} handshake timed out",
            connection_ ? connection_->id() : 0);
  if (handshake_terminal_) {
    return;
  }
  handshake_->cancel();
  onHandshakeDone(HandshakeOutcome::failure(HandshakeFailureReason::timeout()), std::nullopt);
}

void RCConnectionWrapper::disarmHandshakeTimer() {
  if (handshake_timer_ != nullptr) {
    handshake_timer_->disableTimer();
  }
}

void RCConnectionWrapper::onHandshakeDone(HandshakeOutcome outcome,
                                          std::optional<std::chrono::milliseconds> retry_after) {
  finishAttempt(outcome, false, retry_after);
}

ReverseTunnelInitiatorExtension& RCConnectionWrapper::getDownstreamExtension() const {
  return parent_.getDownstreamExtension();
}

Network::ClientConnection& RCConnectionWrapper::connection() { return *connection_; }

Upstream::HostDescriptionConstSharedPtr RCConnectionWrapper::host() { return host_; }

const std::string& RCConnectionWrapper::clusterName() { return cluster_name_; }

Network::ClientConnectionPtr RCConnectionWrapper::releaseConnection() {
  if (!connection_) {
    return nullptr;
  }

  connection_->removeConnectionCallbacks(*this);
  connection_->removeReadFilter(read_filter_);
  // Disarm the deadline so it cannot fire on a connection that is no longer ours, then detach the
  // handshake without a terminal outcome; any residual it captured stays readable via
  // takeHandshakeResidual(). The handshake is absent when the connection is released pre-connect.
  disarmHandshakeTimer();
  if (handshake_ != nullptr) {
    handshake_->cancel();
  }
  return std::move(connection_);
}

void RCConnectionWrapper::onHandshakeData(Buffer::Instance& buffer) {
  // Reads stop at the terminal outcome.
  if (handshake_ != nullptr && !handshake_terminal_) {
    handshake_->onData(buffer);
  }
}

Buffer::InstancePtr RCConnectionWrapper::takeHandshakeResidual() {
  if (!handshake_) {
    return nullptr;
  }
  return handshake_->takeResidual();
}

void RCConnectionWrapper::shutdown() {
  if (shutdown_called_) {
    ENVOY_LOG(debug, "RCConnectionWrapper: Shutdown already called, skipping");
    return;
  }
  shutdown_called_ = true;
  // Do not allow any more callbacks to be called after shutdown.
  handshake_terminal_ = true;

  // Stop the handshake deadline and reads before tearing down the connection.
  handshake_timer_.reset();
  read_filter_->clearParent();

  if (!connection_) {
    ENVOY_LOG(debug, "RCConnectionWrapper: Connection already null, nothing to shutdown");
    return;
  }

  // The handshake is absent when the wrapper is torn down before connect() ran.
  if (handshake_ != nullptr) {
    handshake_->cancel();
  }

  // Get connection info for logging.
  uint64_t connection_id = connection_->id();
  Network::Connection::State state = connection_->state();
  ENVOY_LOG(debug, "RCConnectionWrapper: Shutting down connection ID: {}, state: {}", connection_id,
            static_cast<int>(state));

  connection_->removeConnectionCallbacks(*this);
  connection_->removeReadFilter(read_filter_);

  // Close before deferred-delete so ConnectionImpl is not destroyed with an open socket.
  if (connection_->state() == Network::Connection::State::Open) {
    if (connection_->getSocket()) {
      connection_->getSocket()->ioHandle().resetFileEvents();
    }
    connection_->close(Network::ConnectionCloseType::NoFlush);
  }
  connection_->dispatcher().deferredDelete(std::move(connection_));
}

void RCConnectionWrapper::finishAttempt(HandshakeOutcome outcome, bool closed,
                                        std::optional<std::chrono::milliseconds> retry_after) {
  if (handshake_terminal_) {
    return;
  }
  handshake_terminal_ = true;
  disarmHandshakeTimer();

  if (closed && handshake_) {
    handshake_->cancel();
  }

  if (outcome.accepted) {
    getDownstreamExtension().incrementHandshakeStats(cluster_name_, true, "");
  } else {
    ASSERT(outcome.failure_reason.has_value());
    getDownstreamExtension().incrementHandshakeStats(cluster_name_, false,
                                                     outcome.failure_reason->getNameForStats());
  }

  parent_.onConnectionDone(std::move(reverse_connection_id_), outcome, this, closed, retry_after);
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
