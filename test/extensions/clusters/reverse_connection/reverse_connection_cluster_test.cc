#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/server/bootstrap_extension_config.h"
#include "envoy/stats/scope.h"

#include "source/common/config/metadata.h"
#include "source/common/config/utility.h"
#include "source/common/http/headers.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/socket_interface.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/singleton/threadsafe_singleton.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/clusters/reverse_connection/reverse_connection.h"
#include "source/extensions/transport_sockets/raw_buffer/config.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace ReverseConnection {

class TestLoadBalancerContext : public Upstream::LoadBalancerContextBase {
public:
  TestLoadBalancerContext(const Network::Connection* connection)
      : TestLoadBalancerContext(connection, nullptr) {}
  TestLoadBalancerContext(const Network::Connection* connection,
                          StreamInfo::StreamInfo* request_stream_info)
      : connection_(connection), request_stream_info_(request_stream_info) {}
  TestLoadBalancerContext(const Network::Connection* connection, const std::string& key,
                          const std::string& value)
      : TestLoadBalancerContext(connection) {
    downstream_headers_ =
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{key, value}}};
  }

  // Upstream::LoadBalancerContext.
  std::optional<uint64_t> computeHashKey() override { return 0; }
  const Network::Connection* downstreamConnection() const override { return connection_; }
  StreamInfo::StreamInfo* requestStreamInfo() const override { return request_stream_info_; }
  const Http::RequestHeaderMap* downstreamHeaders() const override {
    return downstream_headers_.get();
  }

  std::optional<uint64_t> hash_key_;
  const Network::Connection* connection_;
  StreamInfo::StreamInfo* request_stream_info_;
  Http::RequestHeaderMapPtr downstream_headers_;
};

class ReverseConnectionClusterTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  std::unique_ptr<TestScopedStaticReloadableFeaturesRuntime> listener_drain_runtime_;

  void setListenerDrainGuard(bool enabled) {
    listener_drain_runtime_.reset();
    listener_drain_runtime_ = std::make_unique<TestScopedStaticReloadableFeaturesRuntime>(
        std::vector<std::pair<std::string, bool>>{{"reverse_tunnel_listener_drain", enabled}});
  }

  ReverseConnectionClusterTest() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(server_context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));

    // Allow timers and file events to be created multiple times during tests.
    ON_CALL(server_context_.dispatcher_, createTimer_(_))
        .WillByDefault(testing::ReturnNew<NiceMock<Event::MockTimer>>());
    ON_CALL(server_context_.dispatcher_, createFileEvent_(_, _, _, _))
        .WillByDefault(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());

    // Create the config.
    config_.set_stat_prefix("test_prefix");

    // Set up bootstrap config with the upstream socket interface extension.
    // Both options_.config_proto_ and bootstrap_ are populated since validation may use either.
    auto* bootstrap_extension = server_context_.options_.config_proto_.add_bootstrap_extensions();
    bootstrap_extension->set_name("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    std::ignore = bootstrap_extension->mutable_typed_config()->PackFrom(config_);
    *server_context_.bootstrap_.add_bootstrap_extensions() = *bootstrap_extension;
  }

  ~ReverseConnectionClusterTest() override = default;

  // Set up the upstream extension components (socket interface and extension).
  void setupUpstreamExtension() {
    // Create the socket interface.
    extension_.reset();
    socket_interface_ =
        std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptor>(server_context_);

    // Create the extension.
    extension_ = std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptorExtension>(
        *socket_interface_, server_context_, config_);

    // Get the registered socket interface from the global registry and set up its extension.
    auto* registered_socket_interface =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    if (registered_socket_interface) {
      auto* registered_acceptor = dynamic_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
          const_cast<Network::SocketInterface*>(registered_socket_interface));
      if (registered_acceptor) {
        // Set up the extension for the registered socket interface.
        registered_acceptor->extension_ = extension_.get();
      }
    }
  }

  void setupFromYaml(const std::string& yaml, bool expect_success = true) {
    if (expect_success) {
      cleanup_timer_ = new Event::MockTimer(&server_context_.dispatcher_);
      EXPECT_CALL(*cleanup_timer_, enableTimer(_, _));
      EXPECT_CALL(*cleanup_timer_, disableTimer()).Times(testing::AnyNumber());
      EXPECT_CALL(initialized_, ready());
    }
    setup(Upstream::parseClusterFromV3Yaml(yaml));
  }

  void setup(const envoy::config::cluster::v3::Cluster& cluster_config) {

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    RevConClusterFactory factory;

    // Parse the ReverseConnectionClusterConfig from the cluster's typed_config.
    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
        rev_con_config;
    THROW_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        cluster_config.cluster_type().typed_config(), validation_visitor_, rev_con_config));

    auto status_or_pair =
        factory.createClusterWithConfig(cluster_config, rev_con_config, factory_context);
    THROW_IF_NOT_OK_REF(status_or_pair.status());

    cluster_ = std::dynamic_pointer_cast<RevConCluster>(status_or_pair.value().first);
    priority_update_cb_ = cluster_->prioritySet().addPriorityUpdateCb(
        [&](uint32_t, const Upstream::HostVector&, const Upstream::HostVector&) {
          membership_updated_.ready();
          return absl::OkStatus();
        });
    ON_CALL(initialized_, ready()).WillByDefault([this] { init_complete_ = true; });
    cluster_->initialize([&]() {
      initialized_.ready();
      return absl::OkStatus();
    });
  }

  void TearDown() override {
    // Do not assert on timer teardown; allow destructor-time disable.

    // Clear extension from registered acceptor before destroying it to avoid dangling pointer
    // when the next test runs (getExtension() would otherwise return stale pointer).
    auto* registered_socket_interface =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    if (registered_socket_interface) {
      auto* registered_acceptor = dynamic_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
          const_cast<Network::SocketInterface*>(registered_socket_interface));
      if (registered_acceptor) {
        registered_acceptor->extension_ = nullptr;
      }
    }

    // Clean up thread local resources if they were set up.
    if (tls_slot_) {
      tls_slot_.reset();
    }
    // Don't reset thread_local_registry_ as it's owned by the extension.
    if (extension_) {
      extension_.reset();
    }
    if (socket_interface_) {
      socket_interface_.reset();
    }
  }

  // Helper function to set up thread local slot for tests.
  void setupThreadLocalSlot() {
    // Check if extension is set up.
    if (!extension_) {
      return;
    }

    // Let the extension create and own its TLS slot and manager to avoid duplicate timer/file
    // event creation.
    extension_->onWorkerThreadInitialized();
  }

  // Helper to add a socket to the manager for testing.
  void addTestSocket(const std::string& node_id, const std::string& cluster_id, int fd = 123) {
    if (!socket_interface_) {
      return;
    }

    auto* local_registry = socket_interface_->getLocalRegistry();
    if (local_registry == nullptr || local_registry->socketManager() == nullptr) {
      return;
    }

    // Create a mock socket. Timer and file event creation will use the ON_CALL defaults.
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
    socket->io_handle_ = std::move(mock_io_handle);

    // Get the socket manager from the thread local registry.
    auto* tls_socket_manager = local_registry->socketManager();
    EXPECT_NE(tls_socket_manager, nullptr);

    // Add the socket to the manager.
    tls_socket_manager->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                            std::chrono::seconds(30));
  }

  // Helper method to call cleanup since this class is a friend of RevConCluster.
  void callCleanup() { cluster_->cleanup(); }

  // The hosts each priority set update added and removed, in order.
  struct HostUpdate {
    Upstream::HostVector added;
    Upstream::HostVector removed;
  };

  void recordHostUpdates() {
    host_update_cb_ = cluster_->prioritySet().addPriorityUpdateCb(
        [this](uint32_t, const Upstream::HostVector& added, const Upstream::HostVector& removed) {
          host_updates_.push_back({added, removed});
          return absl::OkStatus();
        });
  }

  // Holds the callbacks posted to the main thread until runPosted().
  void holdPosts() {
    EXPECT_CALL(server_context_.dispatcher_, post(_)).WillRepeatedly([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });
  }

  void runPosted() {
    std::vector<Event::PostCb> posted = std::move(posted_);
    posted_.clear();
    for (auto& cb : posted) {
      cb();
    }
  }

  Upstream::HostConstSharedPtr chooseNode(const std::string& node_id) {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection, "x-remote-node-id", node_id);
    return RevConCluster::LoadBalancer(cluster_).chooseHost(&lb_context).host;
  }

  const Upstream::HostVector& priorityHosts() {
    return cluster_->prioritySet().hostSetsPerPriority()[0]->hosts();
  }

  // Helper method to create LoadBalancerFactory instance for testing.
  std::unique_ptr<RevConCluster::LoadBalancerFactory> createLoadBalancerFactory() {
    return std::make_unique<RevConCluster::LoadBalancerFactory>(cluster_);
  }

  // Helper method to create ThreadAwareLoadBalancer instance for testing.
  std::unique_ptr<RevConCluster::ThreadAwareLoadBalancer> createThreadAwareLoadBalancer() {
    return std::make_unique<RevConCluster::ThreadAwareLoadBalancer>(cluster_);
  }

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;

  std::shared_ptr<RevConCluster> cluster_;
  NiceMock<ReadyWatcher> membership_updated_;
  ReadyWatcher initialized_;
  Event::MockTimer* cleanup_timer_;
  ::Envoy::Common::CallbackHandlePtr priority_update_cb_;
  ::Envoy::Common::CallbackHandlePtr host_update_cb_;
  std::vector<HostUpdate> host_updates_;
  std::vector<Event::PostCb> posted_;
  bool init_complete_{false};

  // Real thread local slot and registry for reverse connection testing.
  std::unique_ptr<ThreadLocal::TypedSlot<BootstrapReverseConnection::UpstreamSocketThreadLocal>>
      tls_slot_;

  // Real socket interface and extension.
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptorExtension> extension_;

  // Mock thread local instance.
  NiceMock<ThreadLocal::MockInstance> thread_local_;

  // Mock dispatcher.
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};

  // Stats and config.
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_;
};

// Test cluster creation with valid config.
TEST(ReverseConnectionClusterConfigTest, ValidConfig) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  envoy::config::cluster::v3::Cluster cluster_config = Upstream::parseClusterFromV3Yaml(yaml);
  EXPECT_TRUE(cluster_config.has_cluster_type());
  EXPECT_EQ(cluster_config.cluster_type().name(), "envoy.clusters.reverse_connection");
}

// Test cluster creation failure due to invalid load assignment.
TEST_F(ReverseConnectionClusterTest, BadConfigWithLoadAssignment) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    load_assignment:
      cluster_name: name
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8000
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                            "Reverse Conn clusters must have no load assignment configured");
}

// Test cluster creation failure due to wrong load balancing policy.
TEST_F(ReverseConnectionClusterTest, BadConfigWithWrongLbPolicy) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: ROUND_ROBIN
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                            "cluster: LB policy ROUND_ROBIN is not valid for Cluster type "
                            "envoy.clusters.reverse_connection. Only 'CLUSTER_PROVIDED' is allowed "
                            "with cluster type 'REVERSE_CONNECTION'");
}

TEST_F(ReverseConnectionClusterTest, BadConfigFromBaseClusterInitialization) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    eds_cluster_config:
      service_name: service_foo
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                            "eds_cluster_config set in a non-EDS cluster");
}

TEST_F(ReverseConnectionClusterTest, BasicSetup) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

// Test host creation failure due to no context.
TEST_F(ReverseConnectionClusterTest, NoContext) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  EXPECT_CALL(membership_updated_, ready()).Times(0);
  setupFromYaml(yaml);

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hostsPerLocality().get().size());
  EXPECT_EQ(
      0UL,
      cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHostsPerLocality().get().size());

  // No downstream connection => no host.
  {
    TestLoadBalancerContext lb_context(nullptr);
    RevConCluster::LoadBalancer lb(cluster_);
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    Upstream::HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }

  // Test null context. It should return a nullptr.
  {
    RevConCluster::LoadBalancer lb(cluster_);
    Upstream::HostConstSharedPtr host = lb.chooseHost(nullptr).host;
    EXPECT_EQ(host, nullptr);
  }
}

// Test host creation failure due to no headers.
TEST_F(ReverseConnectionClusterTest, NoHeaders) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Downstream connection but no headers => no host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    RevConCluster::LoadBalancer lb(cluster_);
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    Upstream::HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }
}

// Test host creation with no headers and constant host_id_format.
TEST_F(ReverseConnectionClusterTest, NoHeadersAndConstantHostIdFormat) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "test-uuid-123"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Constant host_id_format is valid with no headers.
  {
    NiceMock<Network::MockConnection> connection;
    NiceMock<StreamInfo::MockStreamInfo> stream_info;
    TestLoadBalancerContext lb_context(&connection, &stream_info);
    RevConCluster::LoadBalancer lb(cluster_);

    Upstream::HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_NE(host, nullptr);
    EXPECT_EQ(host->address()->logicalName(), "test-uuid-123");
  }
}

// Test host creation failure due to missing required headers.
TEST_F(ReverseConnectionClusterTest, MissingRequiredHeaders) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Request with unsupported headers but missing all required headers (EnvoyDstNodeUUID,.
  // EnvoyDstClusterUUID, proper Host header).
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection, "x-random-header", "random-value");
    RevConCluster::LoadBalancer lb(cluster_);
    EXPECT_CALL(server_context_.dispatcher_, post(_)).Times(0);
    Upstream::HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }

  // Test with empty header value. This should be skipped and continue to next header.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection, "x-remote-node-id", "");
    RevConCluster::LoadBalancer lb(cluster_);
    Upstream::HostConstSharedPtr host = lb.chooseHost(&lb_context).host;
    EXPECT_EQ(host, nullptr);
  }
}

// Test that validates bootstrap extension must be set up before use.
TEST_F(ReverseConnectionClusterTest, RequiresBootstrapExtension) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Verify cluster was created successfully since bootstrap extension exists.
  EXPECT_NE(cluster_, nullptr);
}

// Test when the socket interface is not registered. In this case, cluster creation should fail.
TEST_F(ReverseConnectionClusterTest, SocketInterfaceNotRegistered) {
  // Temporarily remove the upstream reverse connection socket interface from the registry.
  // This will make Network::socketInterface() return nullptr for the specific name.
  auto saved_factories =
      Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories();

  // Find and remove the specific socket interface factory.
  auto& factories =
      Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories();
  auto it = factories.find("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
  if (it != factories.end()) {
    factories.erase(it);
  }

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  // Cluster creation should fail with a clear error message.
  EXPECT_THROW_WITH_MESSAGE(
      setupFromYaml(yaml, false), EnvoyException,
      "Reverse connection cluster requires the upstream reverse tunnel bootstrap extension "
      "'envoy.bootstrap.reverse_tunnel.upstream_socket_interface' to be configured. Please add it "
      "to bootstrap_extensions in your bootstrap configuration.");

  // Restore the registry.
  Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories() =
      saved_factories;
}

// Test when the socket interface is registered but is the wrong type.
TEST_F(ReverseConnectionClusterTest, SocketInterfaceWrongType) {
  // Create a mock bootstrap extension factory that is NOT a ReverseTunnelAcceptor.
  class WrongTypeFactory : public Server::Configuration::BootstrapExtensionFactory {
  public:
    std::string name() const override {
      return "envoy.bootstrap.reverse_tunnel.upstream_socket_interface";
    }

    Server::BootstrapExtensionCreationResult
    createBootstrapExtension(const Protobuf::Message&,
                             Server::Configuration::ServerFactoryContext&) override {
      return nullptr;
    }

    ProtobufTypes::MessagePtr createEmptyConfigProto() override { return nullptr; }
  };

  // Save current factories.
  auto saved_factories =
      Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories();

  // Register the wrong type factory.
  WrongTypeFactory wrong_factory;
  Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories()
      ["envoy.bootstrap.reverse_tunnel.upstream_socket_interface"] = &wrong_factory;

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  // Cluster creation should fail because the factory is not a ReverseTunnelAcceptor.
  EXPECT_THROW_WITH_MESSAGE(
      setupFromYaml(yaml, false), EnvoyException,
      "Bootstrap extension 'envoy.bootstrap.reverse_tunnel.upstream_socket_interface' exists but "
      "is not of the expected type (ReverseTunnelAcceptor). This indicates a configuration error.");

  // Restore the registry.
  Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories() =
      saved_factories;
}

// Test host creation with socket manager.
TEST_F(ReverseConnectionClusterTest, HostCreationWithSocketManager) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test.
  setupUpstreamExtension();
  // Set up the thread local slot, initializing the socket manager.
  setupThreadLocalSlot();

  // Add test sockets to the socket manager.
  addTestSocket("test-uuid-123", "cluster-123");
  addTestSocket("test-uuid-456", "cluster-456");

  RevConCluster::LoadBalancer lb(cluster_);

  // Test host creation with Host header.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result = lb.chooseHost(&lb_context);
    EXPECT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "test-uuid-123");
  }

  // Test host creation with header mapping to a different node id (test-uuid-456).
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-456"}}};

    auto result = lb.chooseHost(&lb_context);
    EXPECT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "test-uuid-456");
  }

  // Test host creation with HTTP headers.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection, "x-remote-node-id", "test-uuid-123");

    auto result = lb.chooseHost(&lb_context);
    EXPECT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "test-uuid-123");
  }
}

TEST_F(ReverseConnectionClusterTest, HostIdExtractionWithSafeRegex) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Initialize upstream extension and thread local registry for socket manager.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Provide reverse connection sockets for different host_ids.
  addTestSocket("foo.bar", "cluster-foo-bar");
  addTestSocket("node-123", "cluster-node-123");

  RevConCluster::LoadBalancer lb(cluster_);

  // Request: header value "foo.bar" routes to host_id "foo.bar".
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "foo.bar"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "foo.bar");
  }

  // Request: header value "node-123" routes to host_id "node-123".
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "node-123"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "node-123");
  }

  // Request: header value "unknown-node" creates a host even without socket.
  // The socket availability check happens at connection time, not host selection time.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "unknown-node"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "unknown-node");
  }
}

// Test host reuse for requests with same UUID.
TEST_F(ReverseConnectionClusterTest, HostReuse) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add test socket to the socket manager.
  addTestSocket("test-uuid-123", "cluster-123");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create first host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result1 = lb.chooseHost(&lb_context);
    EXPECT_NE(result1.host, nullptr);

    // Create second host with same UUID. We should reuse the same host.
    auto result2 = lb.chooseHost(&lb_context);
    EXPECT_NE(result2.host, nullptr);
    EXPECT_EQ(result1.host, result2.host);
  }
}

TEST_F(ReverseConnectionClusterTest, DrainingNodeCannotReuseCachedHost) {
  setListenerDrainGuard(true);
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("test-node", "test-cluster");
  auto* socket_manager = socket_interface_->getLocalRegistry()->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  auto draining_socket = socket_manager->getConnectionSocket("test-node");
  ASSERT_NE(draining_socket, nullptr);

  EXPECT_CALL(server_context_.dispatcher_, post(_));
  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection, "x-remote-node-id", "test-cluster");
  auto original_host = lb.chooseHost(&lb_context).host;
  ASSERT_NE(original_host, nullptr);
  auto& all_tunnels_draining =
      cluster_->info()->statsScope().counterFromString("upstream_rq_all_tunnels_draining");
  EXPECT_EQ(all_tunnels_draining.value(), 0);

  socket_manager->markSocketDraining(123);
  EXPECT_EQ(lb.chooseHost(&lb_context).host, nullptr);
  EXPECT_EQ(all_tunnels_draining.value(), 1);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-node"}}};
  EXPECT_EQ(lb.chooseHost(&lb_context).host, nullptr);
  EXPECT_EQ(all_tunnels_draining.value(), 2);
  EXPECT_NE(socket_manager->getLifecycleInfo(123), nullptr);

  // Disabling the guard restores cached-host selection, without counting a draining-node miss.
  setListenerDrainGuard(false);
  EXPECT_EQ(lb.chooseHost(&lb_context).host, original_host);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-cluster"}}};
  EXPECT_EQ(lb.chooseHost(&lb_context).host, original_host);
  EXPECT_EQ(all_tunnels_draining.value(), 2);
  setListenerDrainGuard(true);

  // A healthy replacement may reuse the host while the original tunnel is still draining.
  addTestSocket("test-node", "test-cluster", 124);
  EXPECT_EQ(lb.chooseHost(&lb_context).host, original_host);
  EXPECT_EQ(all_tunnels_draining.value(), 2);

  // Unknown keys still create a fallback host and must not count as an all-draining miss.
  EXPECT_CALL(server_context_.dispatcher_, post(_));
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "unknown-node"}}};
  EXPECT_NE(lb.chooseHost(&lb_context).host, nullptr);
  EXPECT_EQ(all_tunnels_draining.value(), 2);
}

// Test different hosts for different UUIDs.
TEST_F(ReverseConnectionClusterTest, DifferentHostsForDifferentUUIDs) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add test sockets to the socket manager.
  addTestSocket("test-uuid-123", "cluster-123");
  addTestSocket("test-uuid-456", "cluster-456");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create first host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result1 = lb.chooseHost(&lb_context);
    EXPECT_NE(result1.host, nullptr);

    // Create second host with different UUID. We should use a different host.
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-456"}}};
    auto result2 = lb.chooseHost(&lb_context);
    EXPECT_NE(result2.host, nullptr);
    EXPECT_NE(result1.host, result2.host);
  }
}

// Test cleanup of hosts.
TEST_F(ReverseConnectionClusterTest, TestCleanup) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add test sockets to the socket manager.
  addTestSocket("test-uuid-123", "cluster-123");
  addTestSocket("test-uuid-456", "cluster-456");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create two hosts.
  Upstream::HostSharedPtr host1, host2;

  // Create first host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result1 = lb.chooseHost(&lb_context);
    EXPECT_NE(result1.host, nullptr);
    host1 = std::const_pointer_cast<Upstream::Host>(result1.host);
  }

  // Create second host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-456"}}};

    auto result2 = lb.chooseHost(&lb_context);
    EXPECT_NE(result2.host, nullptr);
    host2 = std::const_pointer_cast<Upstream::Host>(result2.host);
  }

  // Verify hosts are different.
  EXPECT_NE(host1, host2);

  // Expect the cleanup timer to be enabled after cleanup.
  EXPECT_CALL(*cleanup_timer_, enableTimer(std::chrono::milliseconds(10000), nullptr));

  // Call cleanup via the helper method.
  callCleanup();

  // Verify that hosts can still be accessed after cleanup.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result = lb.chooseHost(&lb_context);
    EXPECT_NE(result.host, nullptr);
  }
}

// Test cleanup of hosts with used hosts.
TEST_F(ReverseConnectionClusterTest, TestCleanupWithUsedHosts) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add test sockets to the socket manager.
  addTestSocket("test-uuid-123", "cluster-123");
  addTestSocket("test-uuid-456", "cluster-456");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create two hosts.
  Upstream::HostSharedPtr host1, host2;

  // Create first host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result1 = lb.chooseHost(&lb_context);
    EXPECT_NE(result1.host, nullptr);
    host1 = std::const_pointer_cast<Upstream::Host>(result1.host);
  }

  // Create second host.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-456"}}};

    auto result2 = lb.chooseHost(&lb_context);
    EXPECT_NE(result2.host, nullptr);
    host2 = std::const_pointer_cast<Upstream::Host>(result2.host);
  }

  // Mark one host as used by acquiring a handle.
  auto handle1 = host1->acquireHandle();
  EXPECT_TRUE(host1->used());

  // Expect the cleanup timer to be enabled after cleanup.
  EXPECT_CALL(*cleanup_timer_, enableTimer(std::chrono::milliseconds(10000), nullptr));

  // Call cleanup via the helper method.
  callCleanup();

  // Verify that the used host is still accessible after cleanup.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-uuid-123"}}};

    auto result = lb.chooseHost(&lb_context);
    EXPECT_NE(result.host, nullptr);
  }

  // Release the handle.
  handle1.reset();
}

// A cleanup() that runs while hosts are queued adds them in its own update and keeps them, and the
// late add then changes nothing, so the priority set holds each host once.
TEST_F(ReverseConnectionClusterTest, CleanupBeforeQueuedHostsAreAdded) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  recordHostUpdates();
  holdPosts();

  auto host1 = chooseNode("node-1");
  auto host2 = chooseNode("node-2");
  ASSERT_NE(host1, nullptr);
  ASSERT_NE(host2, nullptr);

  EXPECT_CALL(*cleanup_timer_, enableTimer(std::chrono::milliseconds(60000), nullptr));
  callCleanup();
  ASSERT_EQ(host_updates_.size(), 1);
  EXPECT_THAT(host_updates_[0].added, UnorderedElementsAre(host1, host2));
  EXPECT_THAT(host_updates_[0].removed, IsEmpty());
  EXPECT_THAT(priorityHosts(), UnorderedElementsAre(host1, host2));
  EXPECT_EQ(chooseNode("node-1"), host1);
  EXPECT_EQ(chooseNode("node-2"), host2);

  // The cleanup emptied the queue, so the next new host posts its own add.
  auto host3 = chooseNode("node-3");
  ASSERT_NE(host3, nullptr);
  EXPECT_EQ(posted_.size(), 2);

  // The first add finds the queue holding only the new host, and the second finds it empty.
  runPosted();
  ASSERT_EQ(host_updates_.size(), 2);
  EXPECT_THAT(host_updates_[1].added, ElementsAre(host3));
  EXPECT_THAT(priorityHosts(), UnorderedElementsAre(host1, host2, host3));
}

// cleanup() keeps a host for one round after a load balancer last chose it, which covers a
// cleanup() between the host's creation and its connection pool taking a handle on it.
TEST_F(ReverseConnectionClusterTest, CleanupKeepsChosenHostOneRound) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  recordHostUpdates();
  EXPECT_CALL(*cleanup_timer_, enableTimer(std::chrono::milliseconds(60000), nullptr)).Times(7);

  // A host no pool holds yet survives the round after its creation. Choosing it again keeps it
  // through the next round too, and the round after that removes it.
  auto host1 = std::const_pointer_cast<Upstream::Host>(chooseNode("node-1"));
  ASSERT_NE(host1, nullptr);
  EXPECT_FALSE(host1->used());
  callCleanup();
  EXPECT_THAT(priorityHosts(), ElementsAre(host1));
  EXPECT_EQ(chooseNode("node-1"), host1);
  callCleanup();
  EXPECT_THAT(priorityHosts(), ElementsAre(host1));
  callCleanup();
  EXPECT_THAT(priorityHosts(), IsEmpty());
  ASSERT_FALSE(host_updates_.empty());
  EXPECT_THAT(host_updates_.back().removed, ElementsAre(host1));

  // The next request to the node creates a new host.
  auto host2 = std::const_pointer_cast<Upstream::Host>(chooseNode("node-1"));
  ASSERT_NE(host2, nullptr);
  EXPECT_NE(host2, host1);

  // A host a pool holds survives every round.
  auto handle = host2->acquireHandle();
  callCleanup();
  callCleanup();
  callCleanup();
  EXPECT_THAT(priorityHosts(), ElementsAre(host2));
  handle.reset();
  callCleanup();
  EXPECT_THAT(priorityHosts(), IsEmpty());
}

// LoadBalancerFactory tests.
TEST_F(ReverseConnectionClusterTest, LoadBalancerFactory) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Test LoadBalancerFactory using helper method.
  auto factory = createLoadBalancerFactory();
  EXPECT_NE(factory, nullptr);

  // Test that the factory creates load balancers.
  Upstream::LoadBalancerParams params{cluster_->prioritySet()};
  auto lb = factory->create(params);
  EXPECT_NE(lb, nullptr);

  // Test that multiple load balancers are different instances.
  auto lb2 = factory->create(params);
  EXPECT_NE(lb2, nullptr);
  EXPECT_NE(lb.get(), lb2.get());

  // Test create() without parameters.
  auto lb3 = factory->create();
  EXPECT_NE(lb3, nullptr);
}

// ThreadAwareLoadBalancer tests
TEST_F(ReverseConnectionClusterTest, ThreadAwareLoadBalancer) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  // Set up the upstream extension for this test
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Test ThreadAwareLoadBalancer using helper method.
  auto thread_aware_lb = createThreadAwareLoadBalancer();
  EXPECT_NE(thread_aware_lb, nullptr);

  // Test initialize() method.
  auto init_status = thread_aware_lb->initialize();
  EXPECT_OK(init_status);

  // Test factory() method.
  auto factory = thread_aware_lb->factory();
  EXPECT_NE(factory, nullptr);

  // Test that factory creates load balancers.
  Upstream::LoadBalancerParams params{cluster_->prioritySet()};
  auto lb = factory->create(params);
  EXPECT_NE(lb, nullptr);
}

// Test no-op methods for load balancer.
TEST_F(ReverseConnectionClusterTest, LoadBalancerNoopMethods) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);

  RevConCluster::LoadBalancer lb(cluster_);

  // Test peekAnotherHost. It should return a nullptr.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    Upstream::HostConstSharedPtr peeked_host = lb.peekAnotherHost(&lb_context);
    EXPECT_EQ(peeked_host, nullptr);
  }

  // Test selectExistingConnection. It should return a nullopt.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    std::vector<uint8_t> hash_key;

    // Create a mock host for testing.
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
    auto selected_connection = lb.selectExistingConnection(&lb_context, *mock_host, hash_key);
    EXPECT_FALSE(selected_connection.has_value());
  }

  // Test lifetimeCallbacks. It should return an empty OptRef.
  {
    auto lifetime_callbacks = lb.lifetimeCallbacks();
    EXPECT_FALSE(lifetime_callbacks.has_value());
  }
}

// UpstreamReverseConnectionAddress tests
class UpstreamReverseConnectionAddressTest : public testing::Test {
public:
  UpstreamReverseConnectionAddressTest() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(server_context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
  }

  void SetUp() override {}

  void TearDown() override {
    // Clean up thread local resources if they were set up.
    if (tls_slot_) {
      tls_slot_.reset();
    }
    // Don't reset thread_local_registry_ as it's owned by the extension.
    if (extension_) {
      extension_.reset();
    }
    if (socket_interface_) {
      socket_interface_.reset();
    }
  }

  // Set up the upstream extension components (socket interface and extension).
  void setupUpstreamExtension() {
    // Create the socket interface.
    extension_.reset();
    socket_interface_ =
        std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptor>(server_context_);

    // Create the extension.
    extension_ = std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptorExtension>(
        *socket_interface_, server_context_, config_);
  }

  // Set up the thread local slot with the extension.
  void setupThreadLocalSlot() {
    // Check if extension is set up
    if (!extension_) {
      return;
    }

    // Let the extension create and manage its own TLS slot and timer.
    extension_->onWorkerThreadInitialized();

    // Get the registered socket interface from the global registry and set up its extension.
    auto* registered_socket_interface =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    if (registered_socket_interface) {
      auto* registered_acceptor = dynamic_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
          const_cast<Network::SocketInterface*>(registered_socket_interface));
      if (registered_acceptor) {
        // Set up the extension for the registered socket interface.
        registered_acceptor->extension_ = extension_.get();
      }
    }
  }

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;

  // Real thread local slot and registry for reverse connection testing.
  std::unique_ptr<ThreadLocal::TypedSlot<BootstrapReverseConnection::UpstreamSocketThreadLocal>>
      tls_slot_;

  // Real socket interface and extension.
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptorExtension> extension_;

  // Configuration for the extension.
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_;

  // Stats store and scope.
  Stats::TestUtil::TestStore stats_store_;
  Stats::ScopeSharedPtr stats_scope_;

  // Thread local mock.
  NiceMock<ThreadLocal::MockInstance> thread_local_;
};

TEST_F(UpstreamReverseConnectionAddressTest, BasicSetup) {
  const std::string node_id = "test-node-123";
  UpstreamReverseConnectionAddress address(node_id);

  // Test basic properties.
  EXPECT_EQ(address.asString(), "127.0.0.1:0");
  EXPECT_EQ(address.asStringView(), "127.0.0.1:0");
  EXPECT_EQ(address.logicalName(), node_id);
  EXPECT_EQ(address.type(), Network::Address::Type::Ip);
  EXPECT_EQ(address.addressType(), "default");
  EXPECT_FALSE(address.networkNamespace().has_value());
}

TEST_F(UpstreamReverseConnectionAddressTest, EqualityOperator) {
  UpstreamReverseConnectionAddress address1("node-1");
  UpstreamReverseConnectionAddress address2("node-1");
  UpstreamReverseConnectionAddress address3("node-2");

  // Same node ID should be equal.
  EXPECT_TRUE(address1 == address2);
  EXPECT_TRUE(address2 == address1);

  // Different node IDs should not be equal.
  EXPECT_FALSE(address1 == address3);
  EXPECT_FALSE(address3 == address1);

  // Test with different address types.
  Network::Address::Ipv4Instance ipv4_address("127.0.0.1", 8080);
  EXPECT_FALSE(address1 == ipv4_address);
}

TEST_F(UpstreamReverseConnectionAddressTest, SocketAddressMethods) {
  UpstreamReverseConnectionAddress address("test-node");

  // Test sockAddr and sockAddrLen.
  const sockaddr* sock_addr = address.sockAddr();
  EXPECT_NE(sock_addr, nullptr);

  socklen_t addr_len = address.sockAddrLen();
  EXPECT_EQ(addr_len, sizeof(struct sockaddr_in));

  // Verify the socket address structure.
  const struct sockaddr_in* addr_in = reinterpret_cast<const struct sockaddr_in*>(sock_addr);
  EXPECT_EQ(addr_in->sin_family, AF_INET);
  EXPECT_EQ(ntohs(addr_in->sin_port), 0);
  EXPECT_EQ(ntohl(addr_in->sin_addr.s_addr), 0x7f000001); // 127.0.0.1
}

// Test IP-related methods for UpstreamReverseConnectionAddress.
TEST_F(UpstreamReverseConnectionAddressTest, IPMethods) {
  UpstreamReverseConnectionAddress address("test-node");

  // Test IP-related methods.
  const Network::Address::Ip* ip = address.ip();
  EXPECT_NE(ip, nullptr);

  // Test IP address properties.
  EXPECT_EQ(ip->addressAsString(), "0.0.0.0:0");
  EXPECT_TRUE(ip->isAnyAddress());
  EXPECT_FALSE(ip->isUnicastAddress());
  EXPECT_EQ(ip->port(), 0);
  EXPECT_EQ(ip->version(), Network::Address::IpVersion::v4);

  // Test additional IP methods.
  EXPECT_FALSE(ip->isLinkLocalAddress());
  EXPECT_FALSE(ip->isUniqueLocalAddress());
  EXPECT_FALSE(ip->isSiteLocalAddress());
  EXPECT_FALSE(ip->isTeredoAddress());

  // Test IPv4/IPv6 methods.
  EXPECT_EQ(ip->ipv4(), nullptr);
  EXPECT_EQ(ip->ipv6(), nullptr);
}

TEST_F(UpstreamReverseConnectionAddressTest, PipeAndInternalAddressMethods) {
  UpstreamReverseConnectionAddress address("test-node");

  // Test pipe and internal address methods.
  EXPECT_EQ(address.pipe(), nullptr);
  EXPECT_EQ(address.envoyInternalAddress(), nullptr);
}

// Test socketInterface() functionality for UpstreamReverseConnectionAddress.
TEST_F(UpstreamReverseConnectionAddressTest, SocketInterfaceWithAvailableInterface) {
  // Set up the upstream extension and thread local slot.
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Create an address instance.
  UpstreamReverseConnectionAddress address("test-node");
  const Network::SocketInterface& socket_interface = address.socketInterface();

  // Should return the upstream reverse connection socket interface.
  EXPECT_NE(&socket_interface, nullptr);

  // Verify that the returned interface is of type ReverseTunnelAcceptor.
  const auto* reverse_tunnel_acceptor =
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(&socket_interface);
  EXPECT_NE(reverse_tunnel_acceptor, nullptr);
}

// Test socketInterface() functionality when the upstream socket interface is not found.
TEST_F(UpstreamReverseConnectionAddressTest, SocketInterfaceWithUnavailableInterface) {
  // Temporarily remove the upstream reverse connection socket interface from the registry
  // This will make Network::socketInterface() return nullptr for the specific name.
  auto saved_factories =
      Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories();

  // Find and remove the specific socket interface factory.
  auto& factories =
      Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories();
  auto it = factories.find("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
  if (it != factories.end()) {
    factories.erase(it);
  }

  // Create an address instance.
  UpstreamReverseConnectionAddress address("test-node");

  // The socketInterface() method should fall back to the default socket interface
  // when the upstream reverse connection socket interface is not found.
  const Network::SocketInterface& socket_interface = address.socketInterface();

  // Should return the default socket interface.
  EXPECT_NE(&socket_interface, nullptr);

  // Verify that it's not the reverse tunnel acceptor type.
  const auto* reverse_tunnel_acceptor =
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(&socket_interface);
  EXPECT_EQ(reverse_tunnel_acceptor, nullptr);

  // Explicitly verify that the returned interface is the one registered with
  // "envoy.extensions.network.socket_interface.default_socket_interface".
  const Network::SocketInterface* default_interface = Network::socketInterface(
      "envoy.extensions.network.socket_interface.default_socket_interface");
  EXPECT_NE(default_interface, nullptr);
  EXPECT_EQ(&socket_interface, default_interface);
  Registry::FactoryRegistry<Server::Configuration::BootstrapExtensionFactory>::factories() =
      saved_factories;
}

// Test logical name for multiple instances of UpstreamReverseConnectionAddress.
TEST_F(UpstreamReverseConnectionAddressTest, MultipleInstances) {
  UpstreamReverseConnectionAddress address1("node-1");
  UpstreamReverseConnectionAddress address2("node-2");

  // Test that different instances have different logical names.
  EXPECT_EQ(address1.logicalName(), "node-1");
  EXPECT_EQ(address2.logicalName(), "node-2");

  // Test that they are not equal.
  EXPECT_FALSE(address1 == address2);
}

TEST_F(UpstreamReverseConnectionAddressTest, EmptyNodeId) {
  UpstreamReverseConnectionAddress address("");

  // Test with empty node ID.
  EXPECT_EQ(address.logicalName(), "");
  EXPECT_EQ(address.asString(), "127.0.0.1:0");
  EXPECT_EQ(address.type(), Network::Address::Type::Ip);
}

TEST_F(UpstreamReverseConnectionAddressTest, LongNodeId) {
  const std::string long_node_id =
      "very-long-node-id-that-might-be-used-in-production-environments";
  UpstreamReverseConnectionAddress address(long_node_id);

  // Test with long node ID.
  EXPECT_EQ(address.logicalName(), long_node_id);
  EXPECT_EQ(address.asString(), "127.0.0.1:0");
  EXPECT_EQ(address.type(), Network::Address::Type::Ip);
}

// Test header-based formatter.
TEST_F(ReverseConnectionClusterTest, HeaderFormatterExpressions) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("production-node", "cluster-production");

  RevConCluster::LoadBalancer lb(cluster_);

  // Test header extraction.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-node-id", "production-node"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "production-node");
  }
}

// Test multiple header formatter combinations.
TEST_F(ReverseConnectionClusterTest, MultipleHeaderFormatters) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-env)%-%REQ(x-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("prod-node-123", "cluster-prod");
  addTestSocket("dev-node-456", "cluster-dev");

  RevConCluster::LoadBalancer lb(cluster_);

  // Test 1: Production environment with node-123.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-env", "prod"}, {"x-node-id", "node-123"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "prod-node-123");
  }

  // Test 2: Development environment with node-456.
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-env", "dev"}, {"x-node-id", "node-456"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "dev-node-456");
  }

  // Test 3: Missing header results in host creation (formatter returns "prod--" when x-node-id is
  // missing).
  {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-env", "prod"}}}; // Missing x-node-id

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr); // Host created for "prod--" (missing node-id becomes "-")
    EXPECT_EQ(result.host->address()->logicalName(), "prod--");
  }
}

// Test connection property formatters.
TEST_F(ReverseConnectionClusterTest, ConnectionPropertyFormatters) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "conn-%DOWNSTREAM_REMOTE_ADDRESS%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("conn-192.168.1.100:8080", "cluster-conn");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create stream info with connection info.
  auto stream_info = std::make_unique<NiceMock<StreamInfo::MockStreamInfo>>();
  auto remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.100", 8080);
  auto local = std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 0);
  Network::ConnectionInfoSetterImpl conn_info(local, remote);
  ON_CALL(*stream_info, downstreamAddressProvider()).WillByDefault(ReturnRef(conn_info));

  NiceMock<Network::MockConnection> connection;
  ON_CALL(connection, streamInfo()).WillByDefault(testing::ReturnRef(*stream_info));
  TestLoadBalancerContext lb_context(&connection, stream_info.get());
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-header", "value"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  EXPECT_EQ(result.host->address()->logicalName(), "conn-192.168.1.100:8080");
}

// Test formatter error handling and edge cases.
TEST_F(ReverseConnectionClusterTest, FormatterErrorHandling) {
  // Test missing header returns nullptr.
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-missing-header)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-other-header", "value"}}};

  // Should return nullptr for missing header.
  auto result = lb.chooseHost(&lb_context);
  EXPECT_EQ(result.host, nullptr);
}

// Test formatter with complex combinations and transformations.
TEST_F(ReverseConnectionClusterTest, ComplexFormatterCombinations) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "svc-%REQ(x-service)%-env-%REQ(x-env)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("svc-api-env-prod", "cluster-complex");

  RevConCluster::LoadBalancer lb(cluster_);

  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-service", "api"}, {"x-env", "prod"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  EXPECT_EQ(result.host->address()->logicalName(), "svc-api-env-prod");
}

// Test scalability with many different host IDs.
TEST_F(ReverseConnectionClusterTest, ScalabilityManyHostIds) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "node-%REQ(x-node-index)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  RevConCluster::LoadBalancer lb(cluster_);

  // Create sockets for 100 different nodes.
  for (int i = 0; i < 100; ++i) {
    std::string node_id = absl::StrCat("node-", i);
    addTestSocket(node_id, absl::StrCat("cluster-", i));
  }

  // Verify each node gets its own host.
  for (int i = 0; i < 100; ++i) {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    std::string node_index = absl::StrCat(i);
    lb_context.downstream_headers_ =
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-node-index", node_index}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), absl::StrCat("node-", i));
  }
}

// Test formatter validation during cluster creation
TEST_F(ReverseConnectionClusterTest, FormatterValidationErrors) {
  // Test invalid format string.
  {
    const std::string yaml = R"EOF(
      name: name
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          cleanup_interval: 10s
          host_id_format: "%INVALID_COMMAND()%"
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                              "Not supported field in StreamInfo: INVALID_COMMAND");
  }

  // Test invalid tenant_id_format.
  {
    const std::string yaml = R"EOF(
      name: name
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          cleanup_interval: 10s
          host_id_format: "%REQ(x-node-id)%"
          tenant_id_format: "%INVALID_COMMAND()%"
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(setupFromYaml(yaml, false), EnvoyException,
                              "Not supported field in StreamInfo: INVALID_COMMAND");
  }
}

// Test concurrent host creation and caching
TEST_F(ReverseConnectionClusterTest, ConcurrentHostCreation) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-concurrent-node)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("concurrent-node-1", "cluster-concurrent");

  RevConCluster::LoadBalancer lb(cluster_);

  // Create multiple concurrent requests for the same node.
  std::vector<Upstream::HostConstSharedPtr> hosts;
  for (int i = 0; i < 10; ++i) {
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-concurrent-node", "concurrent-node-1"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    hosts.push_back(result.host);
  }

  // All should return the same cached host.
  for (size_t i = 1; i < hosts.size(); ++i) {
    EXPECT_EQ(hosts[0], hosts[i]);
  }
}

// Test comprehensive formatter functionality with various format strings.
TEST_F(ReverseConnectionClusterTest, FormatterComprehensiveTests) {
  // Test 1: Simple header extraction.
  {
    const std::string yaml = R"EOF(
      name: name
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          cleanup_interval: 10s
          host_id_format: "%REQ(x-node-id)%"
    )EOF";

    setupFromYaml(yaml);
    setupUpstreamExtension();
    setupThreadLocalSlot();
    addTestSocket("node-123", "cluster-123");

    RevConCluster::LoadBalancer lb(cluster_);
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ =
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-node-id", "node-123"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "node-123");
  }

  // Test 2: Combined format with multiple headers.
  {
    const std::string yaml = R"EOF(
      name: name
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          cleanup_interval: 10s
          host_id_format: "%REQ(x-tenant)%-%REQ(x-region)%"
    )EOF";

    setupFromYaml(yaml);
    setupUpstreamExtension();
    setupThreadLocalSlot();
    addTestSocket("tenant-a-us-west", "cluster-multi");

    RevConCluster::LoadBalancer lb(cluster_);
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{"x-tenant", "tenant-a"}, {"x-region", "us-west"}}};

    auto result = lb.chooseHost(&lb_context);
    ASSERT_NE(result.host, nullptr);
    EXPECT_EQ(result.host->address()->logicalName(), "tenant-a-us-west");
  }

  // Test 3: Missing header should result in no host.
  {
    const std::string yaml = R"EOF(
      name: name
      connect_timeout: 0.25s
      lb_policy: CLUSTER_PROVIDED
      cleanup_interval: 1s
      cluster_type:
        name: envoy.clusters.reverse_connection
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
          cleanup_interval: 10s
          host_id_format: "%REQ(x-missing-header)%"
    )EOF";

    setupFromYaml(yaml);
    setupUpstreamExtension();
    setupThreadLocalSlot();

    RevConCluster::LoadBalancer lb(cluster_);
    NiceMock<Network::MockConnection> connection;
    TestLoadBalancerContext lb_context(&connection);
    lb_context.downstream_headers_ =
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-other-header", "value"}}};

    auto result = lb.chooseHost(&lb_context);
    EXPECT_EQ(result.host, nullptr);
  }
}

class ReverseConnectionClusterWithTenantIsolationTest : public ReverseConnectionClusterTest {
public:
  void SetUp() override {
    ReverseConnectionClusterTest::SetUp();
    // Enable tenant isolation in bootstrap config.
    config_.mutable_enable_tenant_isolation()->set_value(true);
    // Update both bootstrap configs to reflect the change (validation uses bootstrap()).
    auto& bootstrap = server_context_.bootstrap_;
    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
        std::ignore = extension.mutable_typed_config()->PackFrom(config_);
        break;
      }
    }
    // Recreate extension with tenant isolation enabled.
    if (socket_interface_) {
      extension_ = std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptorExtension>(
          *socket_interface_, server_context_, config_);
      auto* registered_socket_interface =
          Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
      if (registered_socket_interface) {
        auto* registered_acceptor =
            dynamic_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
                const_cast<Network::SocketInterface*>(registered_socket_interface));
        if (registered_acceptor) {
          registered_acceptor->extension_ = extension_.get();
        }
      }
    }
    setupUpstreamExtension();
    setupThreadLocalSlot();
    // Ensure tenant isolation is set on the socket manager.
    if (extension_) {
      auto* registry = socket_interface_->getLocalRegistry();
      if (registry && registry->socketManager()) {
        registry->socketManager()->setTenantIsolationEnabled(true);
      }
    }
  }
};

// Test cluster startup validation fails when tenant isolation enabled but tenant_id_format missing.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest,
       ClusterStartupValidationFailsWhenTenantIsolationEnabledButTenantIdFormatMissing) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      setupFromYaml(yaml, false), EnvoyException,
      "tenant_id_format must be configured for reverse connection cluster 'name' when "
      "tenant isolation is enabled in the bootstrap configuration. Please configure "
      "tenant_id_format in the reverse connection cluster configuration.");
}

// Test cluster runtime fails when tenant ID cannot be inferred.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest,
       ClusterRuntimeFailsWhenTenantIdCannotBeInferred) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
        tenant_id_format: "%REQ(x-tenant-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add socket with tenant-scoped identifier.
  addTestSocket("tenant-a:node-1", "tenant-a:cluster-1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  // Don't include x-tenant-id header - tenant_id formatter will return empty.
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-node-id", "node-1"}}};

  auto result = lb.chooseHost(&lb_context);
  // Should fail because tenant_id must be derivable when tenant isolation is enabled.
  ASSERT_EQ(result.host, nullptr);
}

// Test cluster uses tenant-scoped identifier for host lookup.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest,
       ClusterUsesTenantScopedIdentifierForHostLookup) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
        tenant_id_format: "%REQ(x-tenant-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add socket with tenant-scoped identifier.
  addTestSocket("tenant1:node1", "tenant1:cluster1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-tenant-id", "tenant1"}, {"x-node-id", "node1"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  // The cluster should construct "tenant1:node1" internally and resolve to "tenant1:node1".
  EXPECT_EQ(result.host->address()->logicalName(), "tenant1:node1");
}

// Test chooseHost returns nullptr when tenant isolation is enabled but cluster has no
// tenant_id_format configured.
TEST_F(ReverseConnectionClusterTest,
       ChooseHostFailsWhenTenantIsolationEnabledButTenantIdFormatNotConfigured) {
  // Create cluster without tenant_id_format (bootstrap has tenant isolation disabled by default).
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  // Enable tenant isolation on the extension (simulating a config mismatch that validation would
  // normally prevent).
  config_.mutable_enable_tenant_isolation()->set_value(true);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-node-id", "node-1"}}};

  auto result = lb.chooseHost(&lb_context);
  EXPECT_EQ(result.host, nullptr);
}

// Test cluster uses non-scoped identifier when tenant isolation disabled.
TEST_F(ReverseConnectionClusterTest, ClusterUsesNonScopedIdentifierWhenTenantIsolationDisabled) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  // Don't enable tenant isolation - socket manager flag remains false.

  // Add socket with non-tenant-scoped identifier.
  addTestSocket("node1", "cluster1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-node-id", "node1"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  // Should use host_id only, not tenant-scoped.
  EXPECT_EQ(result.host->address()->logicalName(), "node1");
}

// Test cluster tenant ID formatter with dash returns empty.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest,
       ClusterTenantIdFormatterWithDashReturnsEmpty) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
        tenant_id_format: "%REQ(x-tenant-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add socket with tenant-scoped identifier.
  addTestSocket("tenant-a:node-1", "tenant-a:cluster-1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  // Include x-tenant-id header with "-" (default for missing) - should be treated as empty.
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-tenant-id", "-"}, {"x-node-id", "node-1"}}};

  auto result = lb.chooseHost(&lb_context);
  // Should fail because "-" is treated as empty tenant ID.
  ASSERT_EQ(result.host, nullptr);
}

// Test cluster tenant ID formatter with various formatters.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest,
       ClusterTenantIdFormatterWithVariousFormatters) {
  // Test with %REQ(header)% formatter.
  const std::string yaml = R"EOF(
    name: name1
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
        tenant_id_format: "%REQ(x-tenant-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // Add socket with tenant-scoped identifier.
  addTestSocket("tenant1:node1", "tenant1:cluster1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-tenant-id", "tenant1"}, {"x-node-id", "node1"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  EXPECT_EQ(result.host->address()->logicalName(), "tenant1:node1");
}

// Test chooseHost uses requestStreamInfo when available.
TEST_F(ReverseConnectionClusterWithTenantIsolationTest, ClusterUsesRequestStreamInfoWhenAvailable) {
  const std::string yaml = R"EOF(
    name: name1
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-node-id)%"
        tenant_id_format: "%REQ(x-tenant-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("tenant1:node1", "tenant1:cluster1");

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  TestLoadBalancerContext lb_context(&connection, &stream_info);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-tenant-id", "tenant1"}, {"x-node-id", "node1"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);
  EXPECT_EQ(result.host->address()->logicalName(), "tenant1:node1");
}

// --- Cluster membership stats tests ---

// Verify that chooseHost() posts a priority set update for new hosts, and that
// membership_total/membership_healthy/membership_change reflect the actual state.
TEST_F(ReverseConnectionClusterTest, HostCreationUpdatesMembership) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("test-node-1", "test-cluster-1");

  // Capture the callback posted to the dispatcher by chooseHost().
  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-node-1"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);

  // Priority set not yet updated (post hasn't run).
  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // Simulate main thread processing the posted callback.
  EXPECT_CALL(membership_updated_, ready());
  post_cb();

  // Now membership should reflect the new host.
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());
}

// Verify that reusing an existing host does not post another priority set update.
TEST_F(ReverseConnectionClusterTest, HostReuseDoesNotDoubleMembership) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("test-node-1", "test-cluster-1");

  Event::PostCb post_cb;
  // Expect exactly one post (for the first chooseHost only).
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "test-node-1"}}};

  // First call creates the host and posts.
  auto result1 = lb.chooseHost(&lb_context);
  ASSERT_NE(result1.host, nullptr);

  // Run the posted callback.
  EXPECT_CALL(membership_updated_, ready());
  post_cb();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // Second call reuses the host — no additional post expected.
  auto result2 = lb.chooseHost(&lb_context);
  ASSERT_NE(result2.host, nullptr);
  EXPECT_EQ(result1.host, result2.host);

  // Membership unchanged.
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// Verify that hosts created before the main thread runs the posted add share one membership
// update, and that a host created after it starts a new one.
TEST_F(ReverseConnectionClusterTest, MultipleHostsMembershipUpdate) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("node-a", "cluster-a");
  addTestSocket("node-b", "cluster-b");
  recordHostUpdates();
  holdPosts();

  auto host_a = chooseNode("node-a");
  auto host_b = chooseNode("node-b");
  auto host_c = chooseNode("node-c");
  ASSERT_NE(host_a, nullptr);
  ASSERT_NE(host_b, nullptr);
  ASSERT_NE(host_c, nullptr);
  // A queued host is reused without queueing it again.
  EXPECT_EQ(chooseNode("node-a"), host_a);
  EXPECT_EQ(1UL, posted_.size());
  EXPECT_THAT(host_updates_, IsEmpty());
  EXPECT_THAT(priorityHosts(), IsEmpty());

  EXPECT_CALL(membership_updated_, ready());
  runPosted();
  ASSERT_EQ(1UL, host_updates_.size());
  EXPECT_THAT(host_updates_[0].added, UnorderedElementsAre(host_a, host_b, host_c));
  EXPECT_THAT(host_updates_[0].removed, IsEmpty());
  EXPECT_THAT(priorityHosts(), UnorderedElementsAre(host_a, host_b, host_c));
  EXPECT_EQ(3UL, cluster_->prioritySet().hostSetsPerPriority()[0]->healthyHosts().size());

  // A host created after the add ran starts a new batch.
  auto host_d = chooseNode("node-d");
  ASSERT_NE(host_d, nullptr);
  EXPECT_EQ(1UL, posted_.size());
  EXPECT_CALL(membership_updated_, ready());
  runPosted();
  ASSERT_EQ(2UL, host_updates_.size());
  EXPECT_THAT(host_updates_[1].added, ElementsAre(host_d));
  EXPECT_THAT(priorityHosts(), UnorderedElementsAre(host_a, host_b, host_c, host_d));
}

// Verify that cleanup() removes stale hosts from the priority set.
TEST_F(ReverseConnectionClusterTest, CleanupRemovesHostsFromPrioritySet) {
  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("stale-node", "stale-cluster");

  Event::PostCb post_cb;
  EXPECT_CALL(server_context_.dispatcher_, post(_)).WillOnce([&post_cb](Event::PostCb cb) {
    post_cb = std::move(cb);
  });

  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{
      new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "stale-node"}}};

  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);

  // Run the post to add to priority set.
  EXPECT_CALL(membership_updated_, ready());
  post_cb();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());

  // No connection pool holds the host, so the round after the one that clears its selection bit
  // removes it.
  EXPECT_CALL(*cleanup_timer_, enableTimer(_, _)).Times(2);
  callCleanup();
  EXPECT_EQ(1UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
  EXPECT_CALL(membership_updated_, ready());
  callCleanup();

  EXPECT_EQ(0UL, cluster_->prioritySet().hostSetsPerPriority()[0]->hosts().size());
}

// The reverse-connection cluster surfaces currently-reachable tunnels as admin endpoints without
// creating load-balanced hosts.
TEST_F(ReverseConnectionClusterTest, AdminEndpointsExposeReachableTunnels) {
  config_.set_enable_detailed_stats(true);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();

  // The cluster is its own admin endpoint provider.
  EXPECT_EQ(static_cast<const Upstream::AdminEndpointProvider*>(cluster_.get()),
            cluster_->adminEndpointProvider());

  // No tunnels yet: nothing reported, and no load-balanced hosts created.
  EXPECT_TRUE(cluster_->adminEndpoints().empty());

  // Two connections to the same node surface as one endpoint with a count of 2.
  extension_->updateConnectionStats("node-a", "cluster-a", true, false);
  extension_->updateConnectionStats("node-a", "cluster-a", true, false);

  auto endpoints = cluster_->adminEndpoints();
  ASSERT_EQ(1, endpoints.size());
  const auto& ep = endpoints[0];

  // Mirrors a real reverse-tunnel host: placeholder 127.0.0.1:0 address, node id in logicalName,
  // and "cluster:node" in the hostname, weight 1, healthy.
  EXPECT_EQ("node-a", ep.address->logicalName());
  EXPECT_EQ("127.0.0.1:0", ep.address->asString());
  EXPECT_EQ("cluster-a:node-a", ep.hostname);
  EXPECT_EQ(1u, ep.weight);
  EXPECT_EQ(envoy::config::core::v3::HEALTHY, ep.health);

  ASSERT_EQ(1, ep.gauges.size());
  EXPECT_EQ("rt_connection_count", ep.gauges[0].first);
  EXPECT_EQ(2, ep.gauges[0].second);

  // Surfacing admin endpoints does not add load-balanced hosts to the priority set.
  for (const auto& host_set : cluster_->prioritySet().hostSetsPerPriority()) {
    EXPECT_TRUE(host_set->hosts().empty());
  }
}

// A node that already has a real (lazily-created) load-balanced host is not also surfaced as a
// synthetic admin endpoint, so it is never listed twice.
TEST_F(ReverseConnectionClusterTest, AdminEndpointsSkipNodesWithRealHost) {
  config_.set_enable_detailed_stats(true);

  const std::string yaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    cleanup_interval: 1s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
  )EOF";

  setupFromYaml(yaml);
  setupUpstreamExtension();
  setupThreadLocalSlot();
  addTestSocket("node-a", "cluster-a");

  // The reachable-tunnel inventory knows about node-a.
  extension_->updateConnectionStats("node-a", "cluster-a", true, false);
  EXPECT_EQ(1, cluster_->adminEndpoints().size());

  // Route a request to node-a so a real load-balanced host is created for it.
  RevConCluster::LoadBalancer lb(cluster_);
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ =
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{{"x-remote-node-id", "node-a"}}};
  auto result = lb.chooseHost(&lb_context);
  ASSERT_NE(result.host, nullptr);

  // The real host carries the same "cluster:node" hostname as the synthetic endpoint did.
  EXPECT_EQ("cluster-a:node-a", result.host->hostname());

  // Now that node-a has a real host, it is no longer reported as a synthetic endpoint.
  EXPECT_TRUE(cluster_->adminEndpoints().empty());
}

} // namespace ReverseConnection
} // namespace Extensions
} // namespace Envoy
