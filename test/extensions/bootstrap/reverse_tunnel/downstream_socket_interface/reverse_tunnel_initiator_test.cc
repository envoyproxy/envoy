#include <sys/socket.h>

#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_address.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// ReverseTunnelInitiator Test Class.

class ReverseTunnelInitiatorTest : public testing::Test {
protected:
  ReverseTunnelInitiatorTest() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelInitiator>();
  }

  // Create and attach the bootstrap extension through the production factory path.
  void setupExtension() {
    auto extension = socket_interface_->createBootstrapExtension(config_, context_);
    ASSERT_OK(extension);
    bootstrap_extension_ = std::move(*extension);
    extension_ = socket_interface_->getExtension();
    ASSERT_NE(extension_, nullptr);
  }

  // Helper function to set up thread local slot for tests.
  void setupThreadLocalSlot() {
    setupExtension();

    // First, call onServerInitialized to set up the extension reference properly.
    extension_->onServerInitialized(server_);

    // Create a thread local registry with the properly initialized extension.
    thread_local_registry_ =
        std::make_shared<DownstreamSocketThreadLocal>(dispatcher_, *stats_scope_);

    // Create the actual TypedSlot.
    tls_slot_ = ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);

    // Set up the slot to return our registry.
    tls_slot_->set([registry = thread_local_registry_](Event::Dispatcher&) { return registry; });

    // Override the TLS slot with our test version.
    extension_->setTestOnlyTLSRegistry(std::move(tls_slot_));
  }

  void TearDown() override {
    tls_slot_.reset();
    thread_local_registry_.reset();
    bootstrap_extension_.reset();
    extension_ = nullptr;
    socket_interface_.reset();
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Server::MockInstance> server_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};

  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelInitiator> socket_interface_;
  Server::BootstrapExtensionPtr bootstrap_extension_;
  ReverseTunnelInitiatorExtension* extension_{nullptr};

  // Real thread local slot and registry.
  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> thread_local_registry_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);
};

TEST_F(ReverseTunnelInitiatorTest, CreateBootstrapExtension) {
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config;

  auto extension = socket_interface_->createBootstrapExtension(config, context_);
  ASSERT_OK(extension);
  EXPECT_NE(*extension, nullptr);

  // Verify extension is stored in socket interface.
  EXPECT_NE(socket_interface_->getExtension(), nullptr);
}

// Socket creation fails cleanly when the bootstrap extension has not been instantiated.
TEST_F(ReverseTunnelInitiatorTest, SocketWithoutExtensionReturnsNullptr) {
  ReverseTunnelInitiator uninitialized;
  EXPECT_EQ(uninitialized.getExtension(), nullptr);

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "test-cluster";
  config.src_node_id = "test-node";
  config.src_tenant_id = "test-tenant";
  config.remote_cluster = "remote-cluster";
  config.connection_count = 1;
  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);

  auto handle = uninitialized.socket(Network::Socket::Type::Stream, reverse_address,
                                     Network::SocketCreationOptions{});
  EXPECT_EQ(handle, nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, CreateEmptyConfigProto) {
  auto config = socket_interface_->createEmptyConfigProto();
  EXPECT_NE(config, nullptr);

  // Should be able to cast to the correct type.
  auto* typed_config = Protobuf::DynamicCastMessage<
      envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
          DownstreamReverseConnectionSocketInterface>(config.get());
  EXPECT_NE(typed_config, nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, IpFamilySupported) {
  EXPECT_TRUE(socket_interface_->ipFamilySupported(AF_INET));
  EXPECT_TRUE(socket_interface_->ipFamilySupported(AF_INET6));
  EXPECT_FALSE(socket_interface_->ipFamilySupported(AF_UNIX));
}

TEST_F(ReverseTunnelInitiatorTest, GetLocalRegistryNoExtension) {
  auto* registry = socket_interface_->getLocalRegistry();
  EXPECT_EQ(registry, nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, GetLocalRegistryWithExtension) {
  setupThreadLocalSlot();

  auto* registry = socket_interface_->getLocalRegistry();
  EXPECT_NE(registry, nullptr);
  EXPECT_EQ(registry, thread_local_registry_.get());
}

TEST_F(ReverseTunnelInitiatorTest, FactoryName) {
  EXPECT_EQ(socket_interface_->name(),
            "envoy.bootstrap.reverse_tunnel.downstream_socket_interface");
}

TEST_F(ReverseTunnelInitiatorTest, FiveArgSocketOverloadIsNoOp) {
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, Network::Address::Type::Ip,
                                      Network::Address::IpVersion::v4, false,
                                      Network::SocketCreationOptions{}),
            nullptr);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, Network::Address::Type::Ip,
                                      Network::Address::IpVersion::v6, false,
                                      Network::SocketCreationOptions{}),
            nullptr);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Datagram, Network::Address::Type::Ip,
                                      Network::Address::IpVersion::v4, false,
                                      Network::SocketCreationOptions{}),
            nullptr);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, Network::Address::Type::Pipe,
                                      Network::Address::IpVersion::v4, false,
                                      Network::SocketCreationOptions{}),
            nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, SocketMethodWithNonReverseConnectionAddressReturnsNullptr) {
  setupExtension();

  auto ipv4_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, ipv4_address,
                                      Network::SocketCreationOptions{}),
            nullptr);

  auto ipv6_address = std::make_shared<Network::Address::Ipv6Instance>("::1", 8080);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, ipv6_address,
                                      Network::SocketCreationOptions{}),
            nullptr);

  Network::SocketCreationOptions options;
  options.mptcp_enabled_ = true;
  options.max_addresses_cache_size_ = 100;
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, ipv4_address, options),
            nullptr);

  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, nullptr, options), nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, SocketMethodWithReverseConnectionAddress) {
  setupExtension();

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "test-cluster";
  config.src_node_id = "test-node";
  config.src_tenant_id = "test-tenant";
  config.remote_cluster = "remote-cluster";
  config.connection_count = 2;

  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);

  auto socket = socket_interface_->socket(Network::Socket::Type::Stream, reverse_address,
                                          Network::SocketCreationOptions{});
  ASSERT_NE(socket, nullptr);
  EXPECT_TRUE(socket->isOpen());

  auto* reverse_handle = dynamic_cast<ReverseConnectionIOHandle*>(socket.get());
  ASSERT_NE(reverse_handle, nullptr);
  EXPECT_EQ(&reverse_handle->getDownstreamExtension().getStatsScope(), stats_scope_.get());
}

TEST_F(ReverseTunnelInitiatorTest, SocketUsesHandshakeConfiguratorFromExtension) {
  config_.mutable_http_handshake()->set_request_path("/custom/handshake");
  setupThreadLocalSlot();

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "test-cluster";
  config.src_node_id = "test-node";
  config.src_tenant_id = "test-tenant";
  config.remote_cluster = "remote-cluster";
  config.connection_count = 1;

  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);
  auto socket = socket_interface_->socket(Network::Socket::Type::Stream, reverse_address,
                                          Network::SocketCreationOptions{});
  ASSERT_NE(socket, nullptr);
  auto* reverse_handle = dynamic_cast<ReverseConnectionIOHandle*>(socket.get());
  ASSERT_NE(reverse_handle, nullptr);
  EXPECT_EQ(reverse_handle->handshakeConfigurator(), extension_->handshakeConfigurator().get());
}

TEST_F(ReverseTunnelInitiatorTest, SocketMethodWithDatagramReverseAddressReturnsNullptr) {
  setupExtension();

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "test-cluster";
  config.src_node_id = "test-node";
  config.src_tenant_id = "test-tenant";
  config.remote_cluster = "remote-cluster";
  config.connection_count = 1;

  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Datagram, reverse_address,
                                      Network::SocketCreationOptions{}),
            nullptr);
}

TEST_F(ReverseTunnelInitiatorTest, SocketMethodWithEmptyRemoteClusterReturnsNullptr) {
  setupExtension();

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "";
  config.src_node_id = "";
  config.src_tenant_id = "";
  config.remote_cluster = "";
  config.connection_count = 0;

  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);
  EXPECT_EQ(socket_interface_->socket(Network::Socket::Type::Stream, reverse_address,
                                      Network::SocketCreationOptions{}),
            nullptr);
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
