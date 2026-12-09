#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"

#include <string>

#include "source/common/common/logger.h"
#include "source/common/common/macros.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/socket_interface.h"
#include "source/common/network/socket_interface_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

namespace {

// An open socket whose connect() fails, for an onboarding connect with no socket to take, so its
// connection closes as a connect failure.
class FailingConnectIoHandle : public Network::IoSocketHandleImpl {
public:
  using Network::IoSocketHandleImpl::IoSocketHandleImpl;

  Api::SysCallIntResult connect(Network::Address::InstanceConstSharedPtr) override {
    return {-1, SOCKET_ERROR_NOT_SUP};
  }
};

// Creates sockets as the default socket interface does, non-blocking and close-on-exec, whose
// connect() fails.
class FailingConnectSocketInterface : public Network::SocketInterfaceImpl {
protected:
  Network::IoHandlePtr makeSocket(int socket_fd, bool socket_v6only, Network::Socket::Type,
                                  std::optional<int> domain,
                                  const Network::SocketCreationOptions&) const override {
    return std::make_unique<FailingConnectIoHandle>(socket_fd, socket_v6only, domain);
  }
};

const FailingConnectSocketInterface& failingConnectSocketInterface() {
  CONSTRUCT_ON_FIRST_USE(FailingConnectSocketInterface);
}

} // namespace

// ReverseTunnelAcceptor implementation
ReverseTunnelAcceptor::ReverseTunnelAcceptor(Server::Configuration::ServerFactoryContext& context)
    : context_(&context) {
  ENVOY_LOG(debug, "reverse_tunnel: created acceptor");
}

Envoy::Network::IoHandlePtr
ReverseTunnelAcceptor::socket(Envoy::Network::Socket::Type, Envoy::Network::Address::Type,
                              Envoy::Network::Address::IpVersion, bool,
                              const Envoy::Network::SocketCreationOptions&) const {

  ENVOY_LOG(warn, "reverse_tunnel: socket() called without address; returning nullptr");

  // Reverse connection sockets should always have an address.
  return nullptr;
}

Envoy::Network::IoHandlePtr
ReverseTunnelAcceptor::socket(Envoy::Network::Socket::Type socket_type,
                              const Envoy::Network::Address::InstanceConstSharedPtr addr,
                              const Envoy::Network::SocketCreationOptions& options) const {
  ENVOY_LOG(debug, "reverse_tunnel: socket() called for address: {}, node: {}", addr->asString(),
            addr->logicalName());

  // For upstream reverse connections, we need to get the thread-local socket manager
  // and check if there are any cached connections available
  auto* tls_registry = getLocalRegistry();
  if (tls_registry && tls_registry->socketManager()) {
    ENVOY_LOG(trace, "reverse_tunnel: running on dispatcher: {}",
              tls_registry->dispatcher().name());
    auto* socket_manager = tls_registry->socketManager();

    // The address's logical name is the node ID.
    std::string node_id = addr->logicalName();
    ENVOY_LOG(debug, "reverse_tunnel: using node_id: {}", node_id);

    // An onboarding connect takes only the socket onboarding names, so it never takes another
    // parked socket of the node, and never falls back to connecting the synthetic address.
    if (socket_manager->onboardingSlotArmed()) {
      auto socket = socket_manager->takeOnboardingSocket(node_id);
      if (socket == nullptr) {
        // Reached only when the slotted socket closes inside the onboarding call, since the
        // socket manager checks it is parked just before. The failed connect purges the pending
        // streams of the pool that made it, as any connect failure does. A reverse connection
        // host's synthetic address is IPv4.
        return failingConnectSocketInterface().socket(socket_type, Network::Address::Type::Ip,
                                                      Network::Address::IpVersion::v4, false,
                                                      options);
      }
      return std::make_unique<UpstreamReverseConnectionIOHandle>(std::move(socket), node_id,
                                                                 *tls_registry);
    }

    // Try to get a cached socket for the node.
    auto socket = socket_manager->getConnectionSocket(node_id);
    if (socket) {
      ENVOY_LOG(debug, "reverse_tunnel: reusing cached socket for node: {}", node_id);
      // Create IOHandle that owns the socket using RAII.
      auto io_handle = std::make_unique<UpstreamReverseConnectionIOHandle>(std::move(socket),
                                                                           node_id, *tls_registry);
      return io_handle;
    }
    // The node's onboarded sockets sit in a pool this connect's request did not key, or that is
    // full.
    if (extension_ != nullptr && socket_manager->hasOnboardedSockets(node_id)) {
      extension_->onboardingStats().fallback_onboarded_node_.inc();
    }
  }

  // No sockets available, fallback to standard socket interface.
  ENVOY_LOG(debug, "reverse_tunnel: no available connection, falling back to standard socket");
  // Emit a counter to aid diagnostics in NAT scenarios where direct connect will fail.
  if (extension_) {
    auto& scope = extension_->getStatsScope();
    std::string counter_name =
        fmt::format("{}.fallback_no_reverse_socket", extension_->statPrefix());
    Stats::StatNameManagedStorage counter_name_storage(counter_name, scope.symbolTable());
    auto& counter = scope.counterFromStatName(counter_name_storage.statName());
    counter.inc();
  }
  return Network::socketInterface(
             "envoy.extensions.network.socket_interface.default_socket_interface")
      ->socket(socket_type, addr, options);
}

bool ReverseTunnelAcceptor::ipFamilySupported(int domain) {
  return domain == AF_INET || domain == AF_INET6;
}

// Get thread local registry for the current thread.
UpstreamSocketThreadLocal* ReverseTunnelAcceptor::getLocalRegistry() const {
  if (extension_) {
    return extension_->getLocalRegistry();
  }
  return nullptr;
}

// BootstrapExtensionFactory
Server::BootstrapExtensionCreationResult ReverseTunnelAcceptor::createBootstrapExtension(
    const Protobuf::Message& config, Server::Configuration::ServerFactoryContext& context) {
  ENVOY_LOG(debug, "ReverseTunnelAcceptor::createBootstrapExtension()");
  // Cast the config to the proper type.
  const auto& message = MessageUtil::downcastAndValidate<
      const envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
          UpstreamReverseConnectionSocketInterface&>(config, context.messageValidationVisitor());

  // Set the context for this socket interface instance.
  context_ = &context;

  // Return a SocketInterfaceExtension that wraps this socket interface.
  return std::make_unique<ReverseTunnelAcceptorExtension>(*this, context, message);
}

ProtobufTypes::MessagePtr ReverseTunnelAcceptor::createEmptyConfigProto() {
  return std::make_unique<envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::
                              v3::UpstreamReverseConnectionSocketInterface>();
}

REGISTER_FACTORY(ReverseTunnelAcceptor, Server::Configuration::BootstrapExtensionFactory);

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
