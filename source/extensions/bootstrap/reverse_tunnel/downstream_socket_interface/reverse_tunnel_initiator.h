#pragma once

#include <memory>
#include <string>

#include "envoy/network/socket.h"
#include "envoy/registry/registry.h"
#include "envoy/server/bootstrap_extension_config.h"

#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_address.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

/**
 * Socket interface that creates reverse connection sockets.
 * This class implements the SocketInterface interface to provide reverse connection
 * functionality for downstream connections.
 */
class ReverseTunnelInitiator : public Envoy::Network::SocketInterfaceBase,
                               public Envoy::Logger::Loggable<Envoy::Logger::Id::connection> {
public:
  // Default constructor for registry
  ReverseTunnelInitiator() : extension_(nullptr) {}

  /**
   * No-op for reverse connections since we don't have the reverse connection config here.
   */
  Envoy::Network::IoHandlePtr socket(Envoy::Network::Socket::Type, Envoy::Network::Address::Type,
                                     Envoy::Network::Address::IpVersion, bool,
                                     const Envoy::Network::SocketCreationOptions&) const override {
    return nullptr;
  }

  // This makes a reverse connection io handle if the address is a valid reverse connection address.
  // Only supports stream sockets on IP addresses for now.
  Envoy::Network::IoHandlePtr
  socket(Envoy::Network::Socket::Type socket_type,
         const Envoy::Network::Address::InstanceConstSharedPtr addr,
         const Envoy::Network::SocketCreationOptions& options) const override;

  /**
   * @return true if the IP family is supported; supports both v4 and v6.
   */
  bool ipFamilySupported(int domain) override { return domain == AF_INET || domain == AF_INET6; }

  /**
   * @return pointer to the thread-local registry, or nullptr if not available.
   */
  DownstreamSocketThreadLocal* getLocalRegistry() const;

  /**
   * Get the extension instance for accessing cross-thread aggregation capabilities.
   * @return pointer to the extension, or nullptr if not available
   */
  ReverseTunnelInitiatorExtension* getExtension() const { return extension_; }

  // BootstrapExtensionFactory implementation
  Server::BootstrapExtensionCreationResult
  createBootstrapExtension(const Protobuf::Message& config,
                           Server::Configuration::ServerFactoryContext& context) override;

  ProtobufTypes::MessagePtr createEmptyConfigProto() override;

  std::string name() const override {
    return "envoy.bootstrap.reverse_tunnel.downstream_socket_interface";
  }

private:
  ReverseTunnelInitiatorExtension* extension_;
};

DECLARE_FACTORY(ReverseTunnelInitiator);

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
