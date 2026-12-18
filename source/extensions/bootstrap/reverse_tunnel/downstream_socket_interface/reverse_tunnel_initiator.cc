#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"

#include "envoy/network/address.h"
#include "envoy/registry/registry.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/logger.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_address.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

using envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
    DownstreamReverseConnectionSocketInterface;

DownstreamSocketThreadLocal* ReverseTunnelInitiator::getLocalRegistry() const {
  if (!extension_ || !extension_->getLocalRegistry()) {
    return nullptr;
  }
  return extension_->getLocalRegistry();
}

Envoy::Network::IoHandlePtr
ReverseTunnelInitiator::socket(Envoy::Network::Socket::Type socket_type,
                               const Envoy::Network::Address::InstanceConstSharedPtr addr,
                               const Envoy::Network::SocketCreationOptions&) const {

  // Extract reverse connection configuration from address.
  const auto* reverse_addr = dynamic_cast<const ReverseConnectionAddress*>(addr.get());
  if (!reverse_addr || !extension_) {
    ENVOY_LOG(error,
              "reverse_tunnel: invalid reverse connection address or extension not configured");
    return nullptr;
  }
  if (socket_type != Envoy::Network::Socket::Type::Stream ||
      addr->type() != Envoy::Network::Address::Type::Ip) {
    ENVOY_LOG(error, "reverse_tunnel: invalid socket type or address type");
    return nullptr;
  }

  const auto& config = reverse_addr->reverseConnectionConfig();
  if (config.remote_cluster.empty()) {
    ENVOY_LOG(error, "reverse_tunnel: no remote clusters configured");
    return nullptr;
  }

  // Create the socket config.
  ReverseConnectionSocketConfig socket_config;
  socket_config.src_node_id = config.src_node_id;
  socket_config.src_cluster_id = config.src_cluster_id;
  socket_config.src_tenant_id = config.src_tenant_id;
  RemoteClusterConnectionConfig cluster_config(config.remote_cluster, config.connection_count);
  socket_config.remote_clusters.push_back(cluster_config);
  socket_config.handshake_configurator = extension_->handshakeConfigurator();
  socket_config.maintain_interval_ms = extension_->maintainIntervalMs();
  socket_config.handshake_timeout_ms = extension_->handshakeTimeoutMs();

  // Create the socket.
  int domain = addr->ip()->version() == Envoy::Network::Address::IpVersion::v4 ? AF_INET : AF_INET6;
  auto sock_fd = Api::OsSysCallsSingleton::get().socket(domain, SOCK_STREAM, 0);
  if (SOCKET_INVALID(sock_fd.return_value_)) {
    ENVOY_LOG(error, "reverse_tunnel: failed to create socket: {}", errorDetails(sock_fd.errno_));
    return nullptr;
  }

  return std::make_unique<ReverseConnectionIOHandle>(sock_fd.return_value_, socket_config,
                                                     extension_->clusterManager(), *extension_,
                                                     extension_->getStatsScope());
}

Server::BootstrapExtensionCreationResult ReverseTunnelInitiator::createBootstrapExtension(
    const Protobuf::Message& config, Server::Configuration::ServerFactoryContext& context) {
  ENVOY_LOG(info, "ReverseTunnelInitiator::createBootstrapExtension()");
  const auto& message =
      MessageUtil::downcastAndValidate<const DownstreamReverseConnectionSocketInterface&>(
          config, context.messageValidationVisitor());
  // Create the bootstrap extension and store reference to it.
  auto extension = std::make_unique<ReverseTunnelInitiatorExtension>(context, message);
  extension_ = extension.get();
  return extension;
}

ProtobufTypes::MessagePtr ReverseTunnelInitiator::createEmptyConfigProto() {
  return std::make_unique<
      envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
          DownstreamReverseConnectionSocketInterface>();
}

REGISTER_FACTORY(ReverseTunnelInitiator, Server::Configuration::BootstrapExtensionFactory);

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
