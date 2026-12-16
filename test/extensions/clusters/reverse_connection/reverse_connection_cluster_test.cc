#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/extensions/transport_sockets/raw_buffer/v3/raw_buffer.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"
#include "envoy/extensions/upstreams/http/generic/v3/generic_connection_pool.pb.h"
#include "envoy/extensions/upstreams/http/http/v3/http_connection_pool.pb.h"
#include "envoy/extensions/upstreams/http/reverse_tunnel/v3/reverse_tunnel_codec.pb.h"
#include "envoy/extensions/upstreams/http/v3/http_protocol_options.pb.h"
#include "envoy/extensions/upstreams/tcp/v3/tcp_protocol_options.pb.h"
#include "envoy/server/bootstrap_extension_config.h"
#include "envoy/stats/scope.h"

#include "source/common/config/metadata.h"
#include "source/common/config/utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/http2/conn_pool.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/connection_socket_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/socket_interface.h"
#include "source/common/network/utility.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/singleton/threadsafe_singleton.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/clusters/reverse_connection/reverse_connection.h"
#include "source/extensions/transport_sockets/raw_buffer/config.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/http/conn_pool.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xds/type/v3/typed_struct.pb.h"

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

  // Returns node_id's host in the cluster's host map, or nullptr.
  Upstream::HostSharedPtr hostInMap(const std::string& node_id) {
    absl::ReaderMutexLock lock(cluster_->host_map_lock_);
    auto it = cluster_->host_map_.find(node_id);
    return it == cluster_->host_map_.end() ? nullptr : it->second.host_;
  }

  size_t hostMapSize() {
    absl::ReaderMutexLock lock(cluster_->host_map_lock_);
    return cluster_->host_map_.size();
  }

  uint64_t onboardedHostCount() {
    absl::ReaderMutexLock lock(cluster_->host_map_lock_);
    return cluster_->onboarded_hosts_;
  }

  static absl::Status validateOnboardingInfo(const envoy::config::cluster::v3::Cluster& cluster,
                                             const Upstream::ClusterInfo& info) {
    return RevConClusterFactory::validateOnboardingInfo(cluster, info);
  }

  // Runs the factory on cluster_config and returns whether it loads.
  absl::Status loadStatus(const envoy::config::cluster::v3::Cluster& cluster_config) {
    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);
    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
        rev_con_config;
    THROW_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        cluster_config.cluster_type().typed_config(), validation_visitor_, rev_con_config));
    RevConClusterFactory factory;
    return factory.createClusterWithConfig(cluster_config, rev_con_config, factory_context)
        .status();
  }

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

// --- Onboarding tests ---

namespace {

using BootstrapReverseConnection::TunnelOnboardingResult;

constexpr absl::string_view kHttpProtocolOptionsName =
    "envoy.extensions.upstreams.http.v3.HttpProtocolOptions";

// The shape of a cluster that opts in to onboarding.
constexpr absl::string_view kOnboardingClusterYaml = R"EOF(
    name: name
    connect_timeout: 0.25s
    lb_policy: CLUSTER_PROVIDED
    circuit_breakers:
      thresholds:
      - priority: DEFAULT
        max_connections: 8
      per_host_thresholds:
      - priority: DEFAULT
        max_connections: 2
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        common_http_protocol_options:
          idle_timeout: 0s
        explicit_http_config:
          http2_protocol_options:
            connection_keepalive:
              interval: 4s
              timeout: 12s
    cluster_type:
      name: envoy.clusters.reverse_connection
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
        cleanup_interval: 10s
        host_id_format: "%REQ(x-remote-node-id)%"
        onboarding: true
)EOF";

envoy::config::cluster::v3::Cluster onboardingCluster() {
  return Upstream::parseClusterFromV3Yaml(std::string(kOnboardingClusterYaml));
}

void setCircuitBreakers(envoy::config::cluster::v3::Cluster& cluster, uint32_t max_connections,
                        uint32_t max_connections_per_host) {
  cluster.mutable_circuit_breakers()->mutable_thresholds(0)->mutable_max_connections()->set_value(
      max_connections);
  cluster.mutable_circuit_breakers()
      ->mutable_per_host_thresholds(0)
      ->mutable_max_connections()
      ->set_value(max_connections_per_host);
}

// Onboarding runs the real socket manager and a real HTTP/2 pool on a real worker dispatcher, and
// each tunnel is a loopback TCP connection, so the pool's connection ends when, and only when,
// the initiator closes the tunnel the connect took.
class ReverseConnectionOnboardingTest : public ReverseConnectionClusterTest {
public:
  ReverseConnectionOnboardingTest()
      : api_(Api::createApiForTest(simTime())),
        worker_dispatcher_(api_->allocateDispatcher("worker_0")) {
    ON_CALL(server_context_.cluster_manager_, getThreadLocalCluster(_))
        .WillByDefault(Return(&server_context_.cluster_manager_.thread_local_cluster_));
    ON_CALL(server_context_.cluster_manager_.thread_local_cluster_, httpConnPool(_, _, _, _))
        .WillByDefault([this](Upstream::HostConstSharedPtr host,
                              Upstream::ResourcePriority priority, std::optional<Http::Protocol>,
                              Upstream::LoadBalancerContext* context)
                           -> std::optional<Upstream::HttpPoolData> {
          EXPECT_EQ(priority, Upstream::ResourcePriority::Default);
          EXPECT_EQ(context, nullptr);
          if (before_pool_) {
            before_pool_();
          }
          pool_hosts_.push_back(host);
          // As the cluster manager's pool container does, hold a handle on the host for as long
          // as its pool lives.
          PoolEntry& entry = pools_[host];
          if (entry.pool == nullptr) {
            entry.handle = host->acquireHandle();
            entry.pool = Http::Http2::allocateConnPool(*worker_dispatcher_, random_, host, priority,
                                                       nullptr, nullptr, connectivity_state_,
                                                       server_context_.overload_manager_);
            // As the cluster manager does, delete an idle pool and release its host handle.
            entry.pool->addIdleCallback([this, host]() { onPoolIdle(host); });
          }
          return Upstream::HttpPoolData([]() {}, entry.pool.get());
        });
  }

  void TearDown() override {
    // A test's hook and worker set are its own locals, which are gone by now.
    before_pool_ = nullptr;
    worker_priority_set_ = nullptr;
    // The pools close their connections, and so their tunnels, while the socket manager is alive.
    clearPools();
    worker_dispatcher_->clearDeferredDeleteList();
    peers_.clear();
    ReverseConnectionClusterTest::TearDown();
  }

  void setupOnboardingCluster(const envoy::config::cluster::v3::Cluster& cluster_config) {
    setupUpstreamExtension();
    setupThreadLocalSlot();
    cleanup_timer_ = new Event::MockTimer(&server_context_.dispatcher_);
    EXPECT_CALL(*cleanup_timer_, enableTimer(_, _)).Times(testing::AnyNumber());
    EXPECT_CALL(*cleanup_timer_, disableTimer()).Times(testing::AnyNumber());
    EXPECT_CALL(initialized_, ready());
    setup(cluster_config);
    // Read at each call, since a copy held by the mock would outlive the stats it names.
    ON_CALL(server_context_.cluster_manager_.thread_local_cluster_, info()).WillByDefault([this]() {
      return cluster_->info();
    });
    // The worker holds what the main thread's priority set holds, as it does once each update's
    // post runs, unless a test gives it a set of its own.
    ON_CALL(server_context_.cluster_manager_.thread_local_cluster_, prioritySet())
        .WillByDefault([this]() -> const Upstream::PrioritySet& {
          return worker_priority_set_ != nullptr ? *worker_priority_set_ : cluster_->prioritySet();
        });
  }

  void onPoolIdle(const Upstream::HostConstSharedPtr& host) {
    if (clearing_pools_) {
      return;
    }
    auto it = pools_.find(host);
    if (it == pools_.end()) {
      return;
    }
    worker_dispatcher_->deferredDelete(std::move(it->second.pool));
    pools_.erase(it);
  }

  void clearPools() {
    clearing_pools_ = true;
    pools_.clear();
    worker_dispatcher_->clearDeferredDeleteList();
  }

  BootstrapReverseConnection::UpstreamSocketManager& socketManager() {
    return *socket_interface_->getLocalRegistry()->socketManager();
  }

  // Parks a tunnel of node_id on a loopback TCP connection and keeps the initiator's end. Returns
  // the tunnel's FD.
  int parkTunnel(const std::string& node_id, absl::string_view tenant_id = {}) {
    const os_fd_t listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t address_length = sizeof(address);
    RELEASE_ASSERT(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                   "bind failed");
    RELEASE_ASSERT(::listen(listener, 1) == 0, "listen failed");
    RELEASE_ASSERT(
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length) == 0,
        "getsockname failed");
    const os_fd_t initiator = ::socket(AF_INET, SOCK_STREAM, 0);
    const int connected =
        ::connect(initiator, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    RELEASE_ASSERT(connected == 0, "connect failed");
    const os_fd_t tunnel = ::accept(listener, nullptr, nullptr);
    RELEASE_ASSERT(tunnel >= 0, "accept failed");
    ::close(listener);

    auto tunnel_handle = std::make_unique<Network::IoSocketHandleImpl>(tunnel);
    tunnel_handle->setBlocking(false);
    auto initiator_handle = std::make_unique<Network::IoSocketHandleImpl>(initiator);
    initiator_handle->setBlocking(false);
    peers_[tunnel] = std::move(initiator_handle);

    const auto local_address =
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", ntohs(address.sin_port));
    const auto remote_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 0);
    socketManager().addConnectionSocket(
        node_id, "cluster-a",
        std::make_unique<Network::ConnectionSocketImpl>(std::move(tunnel_handle), local_address,
                                                        remote_address),
        std::chrono::seconds(30), true /* rebalanced */, tenant_id);
    return tunnel;
  }

  // Hands the parked tunnel fd to the cluster, as the listener's onboarding does, and runs the
  // worker until the pool's connection writes what it has. The main thread runs its posts at
  // once unless a test holds them, so a new node's host is added after the first call, and the
  // call is made again, as a caller does once the host is added.
  TunnelOnboardingResult onboard(int fd) {
    RevConCluster::LoadBalancer lb(cluster_);
    TunnelOnboardingResult result = socketManager().onboardSocket(fd, lb);
    if (result == TunnelOnboardingResult::HostPending) {
      result = socketManager().onboardSocket(fd, lb);
    }
    runWorker();
    return result;
  }

  void runWorker() {
    for (int i = 0; i < 3; ++i) {
      worker_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
  }

  // Closes the initiator's end of the tunnel fd and runs the worker, so a pooled connection on
  // that tunnel sees the close.
  void closeInitiator(int fd) {
    peers_.erase(fd);
    runWorker();
  }

  // Creates node_id's host as a request does, and the main thread adds it at once, so the worker
  // holds it, since onboarding opens no pool for a host the worker's priority set lacks.
  void addHost(const std::string& node_id) { ASSERT_NE(chooseNode(node_id), nullptr); }

  // Whether the tunnel fd is still parked, without taking it.
  bool isParked(int fd) {
    struct ParkedProbe : public BootstrapReverseConnection::TunnelOnboarding {
      TunnelOnboardingResult onboardTunnel(const std::string&) override {
        return TunnelOnboardingResult::Overflow;
      }
    } probe;
    return socketManager().onboardSocket(fd, probe) != TunnelOnboardingResult::NotParked;
  }

  Api::ApiPtr api_;
  Event::DispatcherPtr worker_dispatcher_;
  NiceMock<Random::MockRandomGenerator> random_;
  Upstream::ClusterConnectivityState connectivity_state_;
  struct PoolEntry {
    // Destroyed after the pool.
    Upstream::HostHandlePtr handle;
    Http::ConnectionPool::InstancePtr pool;
  };
  absl::flat_hash_map<Upstream::HostConstSharedPtr, PoolEntry> pools_;
  std::vector<Upstream::HostConstSharedPtr> pool_hosts_;
  std::function<void()> before_pool_;
  // The worker's own priority set, when a test sets one.
  const Upstream::PrioritySet* worker_priority_set_{nullptr};
  bool clearing_pools_{false};
  absl::flat_hash_map<int, Network::IoHandlePtr> peers_;
};

TEST_F(ReverseConnectionOnboardingTest, OnboardsTheSlottedTunnelWhileAnOlderOneStaysParked) {
  setupOnboardingCluster(onboardingCluster());
  const int older = parkTunnel("node-a");
  const int answered = parkTunnel("node-a");

  EXPECT_EQ(onboard(answered), TunnelOnboardingResult::Onboarded);

  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->logicalName(), "node-a");
  ASSERT_EQ(pool_hosts_.size(), 1);
  EXPECT_EQ(pool_hosts_[0], host);
  EXPECT_EQ(host->stats().cx_total_.value(), 1);
  EXPECT_EQ(host->stats().cx_connect_fail_.value(), 0);
  EXPECT_FALSE(isParked(answered));
  EXPECT_TRUE(isParked(older));
  // The new host joins the priority set like a host a request creates.
  EXPECT_THAT(priorityHosts(), ElementsAre(host));

  // The pool's connection runs on the answered tunnel, so only that tunnel's close ends it.
  EXPECT_EQ(host->stats().cx_active_.value(), 1);
  closeInitiator(older);
  EXPECT_EQ(host->stats().cx_active_.value(), 1);
  closeInitiator(answered);
  EXPECT_EQ(host->stats().cx_active_.value(), 0);
}

// A pool opened before the worker's priority set holds its host would escape a cluster update's
// drain, so a new node's tunnel stays parked until the main thread adds the host.
TEST_F(ReverseConnectionOnboardingTest, NewNodesTunnelWaitsForTheMainThreadToAddItsHost) {
  setupOnboardingCluster(onboardingCluster());
  holdPosts();
  const int tunnel = parkTunnel("node-a");
  RevConCluster::LoadBalancer lb(cluster_);

  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::HostPending);
  runWorker();
  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_THAT(pool_hosts_, testing::IsEmpty());
  EXPECT_THAT(priorityHosts(), testing::IsEmpty());
  EXPECT_TRUE(isParked(tunnel));
  EXPECT_EQ(onboardedHostCount(), 0);
  // A call while the host is still queued refuses too.
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::HostPending);

  runPosted();
  EXPECT_THAT(priorityHosts(), ElementsAre(host));
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  EXPECT_THAT(pool_hosts_, ElementsAre(host));
  EXPECT_EQ(host->stats().cx_active_.value(), 1);
}

// A host a request created waits in the same queue.
TEST_F(ReverseConnectionOnboardingTest, RequestsQueuedHostRefusesOnboardingUntilAdded) {
  setupOnboardingCluster(onboardingCluster());
  holdPosts();
  const int tunnel = parkTunnel("node-a");
  const Upstream::HostConstSharedPtr host = chooseNode("node-a");
  ASSERT_NE(host, nullptr);
  RevConCluster::LoadBalancer lb(cluster_);

  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::HostPending);
  EXPECT_THAT(pool_hosts_, testing::IsEmpty());

  runPosted();
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  EXPECT_THAT(pool_hosts_, ElementsAre(host));
}

// A cluster that left the cluster manager still adds its queued hosts, but posts them to no worker,
// so onboarding reads the worker's own priority set, not the main thread's.
TEST_F(ReverseConnectionOnboardingTest, WorkerWithoutTheHostRefusesThoughTheMainThreadAddedIt) {
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");
  addHost("node-a");
  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_THAT(priorityHosts(), ElementsAre(host));
  // A set with no host set, as a thread-local cluster other than a worker's ClusterEntry can have,
  // and a set whose host set 0 lacks the host, as a worker's has until the main thread's update
  // reaches it.
  Upstream::PrioritySetImpl stale_worker_set;
  worker_priority_set_ = &stale_worker_set;
  RevConCluster::LoadBalancer lb(cluster_);
  for (const bool with_host_set : {false, true}) {
    if (with_host_set) {
      stale_worker_set.getOrCreateHostSet(0);
    }
    EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::HostPending)
        << with_host_set;
    runWorker();
    EXPECT_THAT(pool_hosts_, testing::IsEmpty());
    EXPECT_TRUE(isParked(tunnel));
    // The refusal gives back the count the call took.
    EXPECT_EQ(onboardedHostCount(), 0);
  }

  worker_priority_set_ = nullptr;
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  EXPECT_THAT(pool_hosts_, ElementsAre(host));
}

// New nodes' hosts are created before any of them counts, so a burst makes a host for each, as
// requests do, and the bound refuses the ones past it once they are added. cleanup() removes them.
TEST_F(ReverseConnectionOnboardingTest, BurstOfNewNodesMakesAHostEachAndTheBoundRefusesTheRest) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 1, 1);
  setupOnboardingCluster(cluster_config);
  holdPosts();
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");
  RevConCluster::LoadBalancer lb(cluster_);
  EXPECT_EQ(socketManager().onboardSocket(node_a, lb), TunnelOnboardingResult::HostPending);
  EXPECT_EQ(socketManager().onboardSocket(node_b, lb), TunnelOnboardingResult::HostPending);
  EXPECT_EQ(hostMapSize(), 2);
  EXPECT_EQ(onboardedHostCount(), 0);

  runPosted();
  EXPECT_EQ(socketManager().onboardSocket(node_a, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  // Closing node-a's tunnel frees the cluster breaker, while its host counts until cleanup().
  closeInitiator(node_a);
  EXPECT_EQ(socketManager().onboardSocket(node_b, lb), TunnelOnboardingResult::HostLimit);
  EXPECT_TRUE(isParked(node_b));
  EXPECT_EQ(onboardedHostCount(), 1);

  callCleanup();
  callCleanup();
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_EQ(onboardedHostCount(), 0);
}

// cleanup() adds the queued hosts itself, after which onboarding goes ahead.
TEST_F(ReverseConnectionOnboardingTest, CleanupAddingTheQueuedHostLetsItOnboard) {
  setupOnboardingCluster(onboardingCluster());
  holdPosts();
  const int tunnel = parkTunnel("node-a");
  RevConCluster::LoadBalancer lb(cluster_);
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::HostPending);

  callCleanup();
  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_THAT(priorityHosts(), ElementsAre(host));
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  EXPECT_THAT(pool_hosts_, ElementsAre(host));
}

// A close inside the onboarding call empties the slot before the pool's connect runs.
TEST_F(ReverseConnectionOnboardingTest, EmptySlotFailsTheConnectWhileAnOlderTunnelStaysParked) {
  setupOnboardingCluster(onboardingCluster());
  const int older = parkTunnel("node-a");
  const int answered = parkTunnel("node-a");
  addHost("node-a");

  struct CloseThenOnboard : public BootstrapReverseConnection::TunnelOnboarding {
    CloseThenOnboard(BootstrapReverseConnection::UpstreamSocketManager& manager, int fd,
                     RevConCluster::LoadBalancer& lb)
        : manager_(manager), fd_(fd), lb_(lb) {}
    TunnelOnboardingResult onboardTunnel(const std::string& node_id) override {
      manager_.markSocketDead(fd_);
      return lb_.onboardTunnel(node_id);
    }
    BootstrapReverseConnection::UpstreamSocketManager& manager_;
    const int fd_;
    RevConCluster::LoadBalancer& lb_;
  };
  RevConCluster::LoadBalancer lb(cluster_);
  CloseThenOnboard onboarding(socketManager(), answered, lb);
  EXPECT_EQ(socketManager().onboardSocket(answered, onboarding),
            TunnelOnboardingResult::ConnectFailed);
  runWorker();

  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->stats().cx_connect_fail_.value(), 1);
  EXPECT_EQ(host->stats().cx_active_.value(), 0);
  EXPECT_TRUE(isParked(older));
  // The failed connect gives back the count its call took.
  EXPECT_EQ(onboardedHostCount(), 0);
}

TEST_F(ReverseConnectionOnboardingTest, ClusterBreakerRefusalCreatesNoHost) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 1, 1);
  setupOnboardingCluster(cluster_config);
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");

  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboard(node_b), TunnelOnboardingResult::Overflow);
  EXPECT_EQ(hostInMap("node-b"), nullptr);
  EXPECT_EQ(hostMapSize(), 1);
  EXPECT_EQ(pool_hosts_.size(), 1);
  EXPECT_TRUE(isParked(node_b));
}

TEST_F(ReverseConnectionOnboardingTest, PerHostBreakerRefusalLeavesTheTunnelParked) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 8, 1);
  setupOnboardingCluster(cluster_config);
  const int first = parkTunnel("node-a");
  const int second = parkTunnel("node-a");

  EXPECT_EQ(onboard(first), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboard(second), TunnelOnboardingResult::Overflow);
  EXPECT_EQ(pool_hosts_.size(), 1);
  EXPECT_EQ(hostInMap("node-a")->stats().cx_total_.value(), 1);
  EXPECT_TRUE(isParked(second));
}

TEST_F(ReverseConnectionOnboardingTest, PoolLoadShedLeavesTheTunnelParked) {
  NiceMock<Server::MockLoadShedPoint> load_shed_point;
  ON_CALL(load_shed_point, shouldShedLoad()).WillByDefault(Return(true));
  ON_CALL(server_context_.overload_manager_, getLoadShedPoint(_))
      .WillByDefault(Return(&load_shed_point));
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::LoadShed);
  EXPECT_EQ(hostInMap("node-a")->stats().cx_total_.value(), 0);
  EXPECT_TRUE(isParked(tunnel));
  // The pool goes before the load shed point it holds.
  clearPools();
}

TEST_F(ReverseConnectionOnboardingTest, CreatesNoHostOnceOnboardingCountsMaxConnectionsHosts) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 2, 1);
  setupOnboardingCluster(cluster_config);
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");
  const int node_c = parkTunnel("node-c");
  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboard(node_b), TunnelOnboardingResult::Onboarded);

  // node-a's host counts until cleanup() removes it, after its connection closes.
  closeInitiator(node_a);
  EXPECT_EQ(hostInMap("node-a")->stats().cx_active_.value(), 0);
  EXPECT_EQ(onboard(node_c), TunnelOnboardingResult::HostLimit);
  EXPECT_EQ(hostInMap("node-c"), nullptr);
  EXPECT_TRUE(isParked(node_c));

  callCleanup();
  callCleanup();
  EXPECT_EQ(hostInMap("node-a"), nullptr);
  EXPECT_EQ(onboard(node_c), TunnelOnboardingResult::Onboarded);
  EXPECT_NE(hostInMap("node-c"), nullptr);
}

// A refusal after the pool's fetch leaves no host that cleanup() cannot remove, and no count on
// the bound.
TEST_F(ReverseConnectionOnboardingTest, RefusedOnboardingOfANewNodeLeavesNoHostOnTheBound) {
  bool shed = true;
  NiceMock<Server::MockLoadShedPoint> load_shed_point;
  ON_CALL(load_shed_point, shouldShedLoad()).WillByDefault([&shed]() { return shed; });
  ON_CALL(server_context_.overload_manager_, getLoadShedPoint(_))
      .WillByDefault(Return(&load_shed_point));
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 1, 1);
  setupOnboardingCluster(cluster_config);
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");

  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::LoadShed);
  ASSERT_NE(hostInMap("node-a"), nullptr);
  EXPECT_FALSE(hostInMap("node-a")->used());
  EXPECT_TRUE(isParked(node_a));

  // node-a's host counts nothing, so node-b onboards at the bound before any cleanup.
  shed = false;
  EXPECT_EQ(onboard(node_b), TunnelOnboardingResult::Onboarded);
  callCleanup();
  callCleanup();
  EXPECT_EQ(hostInMap("node-a"), nullptr);
  EXPECT_NE(hostInMap("node-b"), nullptr);
  // Removing the uncounted host leaves node-b's count.
  EXPECT_EQ(onboardedHostCount(), 1);
  clearPools();
}

TEST_F(ReverseConnectionOnboardingTest, RequestHostWithoutATunnelCountsNothingOnTheBound) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 1, 1);
  setupOnboardingCluster(cluster_config);
  const int node_a = parkTunnel("node-a");
  // A request names a node with no tunnel, and the cluster creates its host anyway.
  ASSERT_NE(chooseNode("no-tunnel-node"), nullptr);

  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(hostMapSize(), 2);
  EXPECT_EQ(onboardedHostCount(), 1);
}

// At the bound, onboarding refuses a host a request created, since that host counts nothing yet.
TEST_F(ReverseConnectionOnboardingTest, HostLimitRefusesARequestsHostAtTheBound) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 1, 1);
  setupOnboardingCluster(cluster_config);
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");
  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::Onboarded);
  // Closing node-a's tunnel frees the cluster breaker, while its host counts until cleanup().
  closeInitiator(node_a);
  ASSERT_NE(chooseNode("node-b"), nullptr);

  EXPECT_EQ(onboard(node_b), TunnelOnboardingResult::HostLimit);
  EXPECT_TRUE(isParked(node_b));
  EXPECT_EQ(onboardedHostCount(), 1);
}

TEST_F(ReverseConnectionOnboardingTest, OnboardsTwoTunnelsIntoOneHostWithinItsPerHostLimit) {
  setupOnboardingCluster(onboardingCluster());
  const int first = parkTunnel("node-a");
  const int second = parkTunnel("node-a");

  EXPECT_EQ(onboard(first), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboard(second), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(hostMapSize(), 1);
  const Upstream::HostSharedPtr host = hostInMap("node-a");
  EXPECT_EQ(host->stats().cx_total_.value(), 2);
  EXPECT_THAT(pool_hosts_, ElementsAre(host, host));
  EXPECT_FALSE(isParked(first));
  EXPECT_FALSE(isParked(second));
}

TEST_F(ReverseConnectionOnboardingTest, ThreadLocalClusterOfAnotherClusterRefuses) {
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");
  ON_CALL(server_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(server_context_.cluster_manager_.thread_local_cluster_.cluster_.info_));

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::PoolUnavailable);
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_TRUE(isParked(tunnel));
}

TEST_F(ReverseConnectionOnboardingTest, RuntimeConnectionPoolLimitRefuses) {
  ON_CALL(server_context_.runtime_loader_.snapshot_,
          getInteger("circuit_breakers.name.default.max_connection_pools", _))
      .WillByDefault(Return(8));
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::PoolUnavailable);
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_TRUE(pool_hosts_.empty());
  EXPECT_TRUE(isParked(tunnel));
}

// Each pool outcome maps to its onboarding result, and a refusal deletes the pool only when it
// is empty.
TEST_F(ReverseConnectionOnboardingTest, PoolOutcomesMapToOnboardingResults) {
  setupOnboardingCluster(onboardingCluster());
  NiceMock<Http::ConnectionPool::MockInstance> pool;
  auto& thread_local_cluster = server_context_.cluster_manager_.thread_local_cluster_;
  EXPECT_CALL(thread_local_cluster, httpConnPool(_, _, _, _))
      .WillRepeatedly(Return(Upstream::HttpPoolData([]() {}, &pool)));
  RevConCluster::LoadBalancer lb(cluster_);
  // Sockets an opened connection took, kept so their FDs stay theirs.
  std::vector<Network::ConnectionSocketPtr> taken;

  using Opened = Http::ConnectionPool::OpenIdleConnectionResult;
  const std::vector<std::pair<Opened, TunnelOnboardingResult>> cases = {
      {Opened::Opened, TunnelOnboardingResult::Onboarded},
      {Opened::Overflow, TunnelOnboardingResult::Overflow},
      {Opened::LoadShed, TunnelOnboardingResult::LoadShed},
      {Opened::ConnectionFailure, TunnelOnboardingResult::ConnectFailed},
      {Opened::NotSupported, TunnelOnboardingResult::PoolUnavailable},
      {Opened::Draining, TunnelOnboardingResult::PoolUnavailable},
  };
  for (const auto& [opened, expected] : cases) {
    const int tunnel = parkTunnel("node-a");
    addHost("node-a");
    EXPECT_CALL(pool, openIdleConnection()).WillOnce([&, opened = opened]() {
      if (opened == Opened::Opened) {
        taken.push_back(socketManager().takeOnboardingSocket("node-a"));
      }
      return opened;
    });
    ON_CALL(pool, isIdle()).WillByDefault(Return(true));
    EXPECT_CALL(pool, drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete))
        .Times(opened == Opened::Opened ? 0 : 1);
    EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), expected) << static_cast<int>(opened);
    testing::Mock::VerifyAndClearExpectations(&pool);
  }

  // A pool that holds a connection stays after a refusal.
  const int busy = parkTunnel("node-a");
  EXPECT_CALL(pool, openIdleConnection()).WillOnce(Return(Opened::LoadShed));
  ON_CALL(pool, isIdle()).WillByDefault(Return(false));
  EXPECT_CALL(pool, drainConnections(_)).Times(0);
  EXPECT_EQ(socketManager().onboardSocket(busy, lb), TunnelOnboardingResult::LoadShed);
  testing::Mock::VerifyAndClearExpectations(&pool);

  // An opened connection that did not take the socket fails, and leaves the pool alone.
  EXPECT_CALL(pool, openIdleConnection()).WillOnce(Return(Opened::Opened));
  EXPECT_CALL(pool, drainConnections(_)).Times(0);
  EXPECT_EQ(socketManager().onboardSocket(busy, lb), TunnelOnboardingResult::ConnectFailed);
  testing::Mock::VerifyAndClearExpectations(&pool);

  EXPECT_CALL(thread_local_cluster, httpConnPool(_, _, _, _)).WillOnce(Return(std::nullopt));
  EXPECT_EQ(socketManager().onboardSocket(busy, lb), TunnelOnboardingResult::PoolUnavailable);
  socketManager().markSocketDead(busy);
}

// The cluster onboards only the socket a socket manager's slot holds, so a direct call cannot take
// the node's oldest parked socket.
TEST_F(ReverseConnectionOnboardingTest, DirectCallWithoutAnArmedSlotRefuses) {
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");
  RevConCluster::LoadBalancer lb(cluster_);

  EXPECT_EQ(lb.onboardTunnel("node-a"), TunnelOnboardingResult::NotParked);
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_TRUE(pool_hosts_.empty());
  EXPECT_TRUE(isParked(tunnel));

  // A worker with no socket manager refuses too.
  auto* registered = const_cast<BootstrapReverseConnection::ReverseTunnelAcceptor*>(
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(
          Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface")));
  ASSERT_NE(registered, nullptr);
  registered->extension_ = nullptr;
  EXPECT_EQ(lb.onboardTunnel("node-a"), TunnelOnboardingResult::NotParked);
  registered->extension_ = extension_.get();
  EXPECT_EQ(hostMapSize(), 0);
}

// Two calls for one node whose host counts nothing yet overlap: the inner one onboards while the
// outer one is refused, so the outer call's refusal must not give back the count the inner one's
// connection holds.
TEST_F(ReverseConnectionOnboardingTest, OverlappingRefusalKeepsAnOnboardedHostCounted) {
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 2, 1);
  setupOnboardingCluster(cluster_config);
  const int tunnel = parkTunnel("node-a");
  addHost("node-a");
  RevConCluster::LoadBalancer lb(cluster_);

  TunnelOnboardingResult inner = TunnelOnboardingResult::NotEnabled;
  bool inner_ran = false;
  before_pool_ = [&]() {
    if (inner_ran) {
      return;
    }
    inner_ran = true;
    // The inner call opens the host's first connection, filling its per-host limit of 1, so the
    // outer call's own pool call is refused.
    inner = lb.onboardTunnel("node-a");
  };
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::ConnectFailed);
  runWorker();
  EXPECT_EQ(inner, TunnelOnboardingResult::Onboarded);

  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->stats().cx_active_.value(), 1);
  EXPECT_EQ(onboardedHostCount(), 1);
}

// Two calls for one node whose host counts nothing yet overlap: the inner one is refused while the
// outer one is still in flight, so the inner call's refusal must not give back the count the outer
// one goes on to use.
TEST_F(ReverseConnectionOnboardingTest, RefusalDuringAnotherCallInFlightKeepsTheHostCounted) {
  bool shed = false;
  NiceMock<Server::MockLoadShedPoint> load_shed_point;
  ON_CALL(load_shed_point, shouldShedLoad()).WillByDefault([&shed]() { return shed; });
  ON_CALL(server_context_.overload_manager_, getLoadShedPoint(_))
      .WillByDefault(Return(&load_shed_point));
  auto cluster_config = onboardingCluster();
  setCircuitBreakers(cluster_config, 2, 2);
  setupOnboardingCluster(cluster_config);
  const int tunnel = parkTunnel("node-a");
  addHost("node-a");
  RevConCluster::LoadBalancer lb(cluster_);

  TunnelOnboardingResult inner = TunnelOnboardingResult::NotEnabled;
  bool inner_ran = false;
  before_pool_ = [&]() {
    if (inner_ran) {
      return;
    }
    inner_ran = true;
    shed = true;
    inner = lb.onboardTunnel("node-a");
    shed = false;
  };
  EXPECT_EQ(socketManager().onboardSocket(tunnel, lb), TunnelOnboardingResult::Onboarded);
  runWorker();
  EXPECT_EQ(inner, TunnelOnboardingResult::LoadShed);

  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->stats().cx_active_.value(), 1);
  EXPECT_EQ(onboardedHostCount(), 1);
  // The pools go before the load shed point they hold.
  clearPools();
}

// The main thread's cleanup() can run after it adds the host and before the pool takes its handle
// on it.
TEST_F(ReverseConnectionOnboardingTest, CleanupBetweenHostCreationAndThePoolsHandleKeepsTheHost) {
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");
  before_pool_ = [this]() {
    ASSERT_NE(hostInMap("node-a"), nullptr);
    EXPECT_FALSE(hostInMap("node-a")->used());
    callCleanup();
  };

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::Onboarded);
  before_pool_ = nullptr;
  const Upstream::HostSharedPtr host = hostInMap("node-a");
  ASSERT_NE(host, nullptr);
  EXPECT_TRUE(host->used());
  callCleanup();
  EXPECT_EQ(hostInMap("node-a"), host);
  EXPECT_THAT(priorityHosts(), ElementsAre(host));
}

TEST_F(ReverseConnectionOnboardingTest, TenantIsolatedTunnelOnboardsUnderItsTenantScopedHost) {
  config_.mutable_enable_tenant_isolation()->set_value(true);
  auto cluster_config = onboardingCluster();
  envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
      rev_con_config;
  ASSERT_TRUE(cluster_config.cluster_type().typed_config().UnpackTo(&rev_con_config));
  rev_con_config.set_tenant_id_format("%REQ(x-tenant-id)%");
  std::ignore =
      cluster_config.mutable_cluster_type()->mutable_typed_config()->PackFrom(rev_con_config);
  setupOnboardingCluster(cluster_config);
  const int tenant_a = parkTunnel("node-a", "tenant-a");
  const int tenant_b = parkTunnel("node-a", "tenant-b");

  EXPECT_EQ(onboard(tenant_a), TunnelOnboardingResult::Onboarded);
  const std::string scoped_node =
      BootstrapReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a",
                                                                                        "node-a");
  const Upstream::HostSharedPtr host = hostInMap(scoped_node);
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(hostInMap("node-a"), nullptr);
  EXPECT_EQ(hostMapSize(), 1);
  EXPECT_FALSE(isParked(tenant_a));
  EXPECT_TRUE(isParked(tenant_b));

  // A request for the tenant's node reaches the host onboarding created.
  NiceMock<Network::MockConnection> connection;
  TestLoadBalancerContext lb_context(&connection);
  lb_context.downstream_headers_ = Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{
      {"x-remote-node-id", "node-a"}, {"x-tenant-id", "tenant-a"}}};
  EXPECT_EQ(RevConCluster::LoadBalancer(cluster_).chooseHost(&lb_context).host, host);
}

TEST_F(ReverseConnectionOnboardingTest, OnboardsEachTunnelIntoItsOwnNodesHost) {
  setupOnboardingCluster(onboardingCluster());
  const int node_a = parkTunnel("node-a");
  const int node_b = parkTunnel("node-b");

  EXPECT_EQ(onboard(node_a), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboard(node_b), TunnelOnboardingResult::Onboarded);

  const Upstream::HostSharedPtr host_a = hostInMap("node-a");
  const Upstream::HostSharedPtr host_b = hostInMap("node-b");
  ASSERT_NE(host_a, nullptr);
  ASSERT_NE(host_b, nullptr);
  EXPECT_THAT(pool_hosts_, ElementsAre(host_a, host_b));
  EXPECT_EQ(host_a->stats().cx_total_.value(), 1);
  EXPECT_EQ(host_b->stats().cx_total_.value(), 1);
  closeInitiator(node_a);
  EXPECT_EQ(host_a->stats().cx_active_.value(), 0);
  EXPECT_EQ(host_b->stats().cx_active_.value(), 1);
}

TEST_F(ReverseConnectionOnboardingTest, ClusterWithoutTheOptInRefuses) {
  auto cluster_config = onboardingCluster();
  envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
      rev_con_config;
  ASSERT_TRUE(cluster_config.cluster_type().typed_config().UnpackTo(&rev_con_config));
  rev_con_config.set_onboarding(false);
  std::ignore =
      cluster_config.mutable_cluster_type()->mutable_typed_config()->PackFrom(rev_con_config);
  setupOnboardingCluster(cluster_config);
  const int tunnel = parkTunnel("node-a");

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::NotEnabled);
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_TRUE(pool_hosts_.empty());
  EXPECT_TRUE(isParked(tunnel));
}

TEST_F(ReverseConnectionOnboardingTest, ClusterWithNoThreadLocalInstanceRefuses) {
  setupOnboardingCluster(onboardingCluster());
  const int tunnel = parkTunnel("node-a");
  EXPECT_CALL(server_context_.cluster_manager_, getThreadLocalCluster(_)).WillOnce(Return(nullptr));

  EXPECT_EQ(onboard(tunnel), TunnelOnboardingResult::PoolUnavailable);
  EXPECT_EQ(hostMapSize(), 0);
  EXPECT_TRUE(isParked(tunnel));
}

// Each case breaks one invariant of a cluster that onboards, and fails to load.
struct OnboardingRefusal {
  std::string name;
  std::function<void(envoy::config::cluster::v3::Cluster&)> mutate;
  std::string reason;
  // False for a shape that the cluster refuses without the opt-in too.
  bool loads_without_onboarding{true};
};

// A tls transport socket, which negotiates ALPN.
void useTlsTransportSocket(envoy::config::cluster::v3::Cluster& cluster) {
  auto* transport_socket = cluster.mutable_transport_socket();
  transport_socket->set_name("envoy.transport_sockets.tls");
  std::ignore = transport_socket->mutable_typed_config()->PackFrom(
      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext());
}

void mutateHttpOptions(
    envoy::config::cluster::v3::Cluster& cluster,
    const std::function<void(envoy::extensions::upstreams::http::v3::HttpProtocolOptions&)>&
        mutate) {
  auto& any =
      (*cluster.mutable_typed_extension_protocol_options())[std::string(kHttpProtocolOptionsName)];
  envoy::extensions::upstreams::http::v3::HttpProtocolOptions options;
  RELEASE_ASSERT(any.UnpackTo(&options), "unpack failed");
  mutate(options);
  std::ignore = any.PackFrom(options);
}

// The same cluster written with the deprecated cluster-level protocol options.
void useDeprecatedProtocolOptions(envoy::config::cluster::v3::Cluster& cluster) {
  cluster.mutable_typed_extension_protocol_options()->clear();
  auto* keepalive = cluster.mutable_http2_protocol_options()->mutable_connection_keepalive();
  keepalive->mutable_interval()->set_seconds(4);
  keepalive->mutable_timeout()->set_seconds(12);
  cluster.mutable_common_http_protocol_options()->mutable_idle_timeout();
}

std::vector<OnboardingRefusal> onboardingRefusals() {
  using HttpProtocolOptions = envoy::extensions::upstreams::http::v3::HttpProtocolOptions;
  using Cluster = envoy::config::cluster::v3::Cluster;
  return {
      {"Http1",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_explicit_http_config()->mutable_http_protocol_options();
         });
       },
       "must use explicit HTTP/2"},
      {"DownstreamProtocol",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_use_downstream_protocol_config()->mutable_http2_protocol_options();
         });
       },
       "must use explicit HTTP/2"},
      {"NoKeepalive",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_explicit_http_config()
               ->mutable_http2_protocol_options()
               ->clear_connection_keepalive();
         });
       },
       "needs an HTTP/2 connection_keepalive interval of at least 1s"},
      {"KeepaliveWithoutInterval",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_explicit_http_config()
               ->mutable_http2_protocol_options()
               ->mutable_connection_keepalive()
               ->clear_interval();
         });
       },
       "needs an HTTP/2 connection_keepalive interval of at least 1s"},
      {"KeepaliveIntervalBelowOneSecond",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           auto* interval = o.mutable_explicit_http_config()
                                ->mutable_http2_protocol_options()
                                ->mutable_connection_keepalive()
                                ->mutable_interval();
           interval->set_seconds(0);
           interval->set_nanos(999000000);
         });
       },
       "needs an HTTP/2 connection_keepalive interval of at least 1s"},
      {"IdleTimeoutUnset",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_common_http_protocol_options()->clear_idle_timeout();
         });
       },
       "needs an idle_timeout of 0"},
      {"IdleTimeoutSet",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_common_http_protocol_options()->mutable_idle_timeout()->set_seconds(3600);
         });
       },
       "needs an idle_timeout of 0"},
      {"MaxRequestsPerConnection",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_common_http_protocol_options()
               ->mutable_max_requests_per_connection()
               ->set_value(100);
         });
       },
       "must not set max_requests_per_connection"},
      {"ClusterLevelMaxRequestsPerConnection",
       [](Cluster& c) { c.mutable_max_requests_per_connection()->set_value(100); },
       "must not set max_requests_per_connection"},
      {"MaxConnectionDuration",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_common_http_protocol_options()->mutable_max_connection_duration()->set_seconds(
               60);
         });
       },
       "must not set max_connection_duration"},
      {"NoThresholds", [](Cluster& c) { c.mutable_circuit_breakers()->clear_thresholds(); },
       "needs a default-priority max_connections above 0"},
      {"HighPriorityThresholdsOnly",
       [](Cluster& c) {
         c.mutable_circuit_breakers()->mutable_thresholds(0)->set_priority(
             envoy::config::core::v3::HIGH);
       },
       "needs a default-priority max_connections above 0"},
      {"DefaultThresholdsWithoutMaxConnections",
       [](Cluster& c) {
         auto* thresholds = c.mutable_circuit_breakers()->mutable_thresholds(0);
         thresholds->clear_max_connections();
         thresholds->mutable_max_requests()->set_value(8);
       },
       "needs a default-priority max_connections above 0"},
      {"NoPerHostThresholds",
       [](Cluster& c) { c.mutable_circuit_breakers()->clear_per_host_thresholds(); },
       "needs a default-priority per_host_thresholds max_connections above 0"},
      {"HighPriorityPerHostThresholdsOnly",
       [](Cluster& c) {
         c.mutable_circuit_breakers()->mutable_per_host_thresholds(0)->set_priority(
             envoy::config::core::v3::HIGH);
       },
       "needs a default-priority per_host_thresholds max_connections above 0"},
      {"MaxConnectionPools",
       [](Cluster& c) {
         c.mutable_circuit_breakers()
             ->mutable_thresholds(0)
             ->mutable_max_connection_pools()
             ->set_value(8);
       },
       "must not set max_connection_pools"},
      {"HighPriorityMaxConnectionPools",
       [](Cluster& c) {
         auto* high = c.mutable_circuit_breakers()->add_thresholds();
         high->set_priority(envoy::config::core::v3::HIGH);
         high->mutable_max_connection_pools()->set_value(8);
       },
       "must not set max_connection_pools"},
      {"PerUpstreamPreconnectRatio",
       [](Cluster& c) {
         c.mutable_preconnect_policy()->mutable_per_upstream_preconnect_ratio()->set_value(2);
       },
       "must leave the preconnect ratios at 1"},
      {"PredictivePreconnectRatio",
       [](Cluster& c) {
         c.mutable_preconnect_policy()->mutable_predictive_preconnect_ratio()->set_value(2);
       },
       "must leave the preconnect ratios at 1"},
      {"HealthCheck",
       [](Cluster& c) {
         auto* health_check = c.add_health_checks();
         health_check->mutable_timeout()->set_seconds(1);
         health_check->mutable_interval()->set_seconds(1);
         health_check->mutable_unhealthy_threshold()->set_value(1);
         health_check->mutable_healthy_threshold()->set_value(1);
         health_check->mutable_tcp_health_check();
       },
       "must not set health checks"},
      {"OutlierDetection", [](Cluster& c) { c.mutable_outlier_detection(); },
       "must not set outlier detection"},
      {"AutoSni",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_upstream_http_protocol_options()->set_auto_sni(true);
         });
       },
       "must not set auto_sni, override_auto_sni_header or auto_san_validation"},
      {"OverrideAutoSniHeader",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_upstream_http_protocol_options()->set_override_auto_sni_header("x-sni");
         });
       },
       "must not set auto_sni, override_auto_sni_header or auto_san_validation"},
      {"AutoSanValidation",
       [](Cluster& c) {
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           o.mutable_upstream_http_protocol_options()->set_auto_san_validation(true);
         });
       },
       "must not set auto_sni, override_auto_sni_header or auto_san_validation"},
      {"ConnectionPoolPerDownstreamConnection",
       [](Cluster& c) { c.set_connection_pool_per_downstream_connection(true); },
       "must not set connection_pool_per_downstream_connection"},
      {"CloseConnectionsOnHostSetChange",
       [](Cluster& c) {
         c.mutable_common_lb_config()->set_close_connections_on_host_set_change(true);
       },
       "must not set close_connections_on_host_set_change"},
      {"DeprecatedHttp2WithoutKeepalive",
       [](Cluster& c) {
         useDeprecatedProtocolOptions(c);
         c.mutable_http2_protocol_options()->clear_connection_keepalive();
       },
       "needs an HTTP/2 connection_keepalive interval of at least 1s"},
      {"DeprecatedIdleTimeoutUnset",
       [](Cluster& c) {
         useDeprecatedProtocolOptions(c);
         c.mutable_common_http_protocol_options()->clear_idle_timeout();
       },
       "needs an idle_timeout of 0"},
      {"ZeroMaxConnections",
       [](Cluster& c) {
         c.mutable_circuit_breakers()->mutable_thresholds(0)->mutable_max_connections()->set_value(
             0);
       },
       "needs a default-priority max_connections above 0"},
      {"ZeroPerHostMaxConnections",
       [](Cluster& c) {
         c.mutable_circuit_breakers()
             ->mutable_per_host_thresholds(0)
             ->mutable_max_connections()
             ->set_value(0);
       },
       "needs a default-priority per_host_thresholds max_connections above 0"},
      {"AutoConfig",
       [](Cluster& c) {
         useTlsTransportSocket(c);
         mutateHttpOptions(c, [](HttpProtocolOptions& o) {
           auto http2 = o.explicit_http_config().http2_protocol_options();
           *o.mutable_auto_config()->mutable_http2_protocol_options() = http2;
           o.mutable_auto_config()->mutable_http_protocol_options();
         });
       },
       "must not use auto_config"},
      {"TransportSocketMatches",
       [](Cluster& c) {
         auto* match = c.add_transport_socket_matches();
         match->set_name("raw");
         match->mutable_transport_socket()->set_name("envoy.transport_sockets.raw_buffer");
         std::ignore = match->mutable_transport_socket()->mutable_typed_config()->PackFrom(
             envoy::extensions::transport_sockets::raw_buffer::v3::RawBuffer());
       },
       "must not set transport_socket_matches or transport_socket_matcher"},
      {"TransportSocketMatcher",
       [](Cluster& c) { c.mutable_transport_socket_matcher()->mutable_on_no_match(); },
       "must not set transport_socket_matches or transport_socket_matcher", false},
      {"ProxyProtocolTransportSocket",
       [](Cluster& c) {
         auto* transport_socket = c.mutable_transport_socket();
         transport_socket->set_name("envoy.transport_sockets.upstream_proxy_protocol");
         transport_socket->mutable_typed_config()->set_type_url(
             "type.googleapis.com/"
             "envoy.extensions.transport_sockets.proxy_protocol.v3.ProxyProtocolUpstreamTransport");
       },
       "must use a raw_buffer or tls transport socket, not "
       "envoy.extensions.transport_sockets.proxy_protocol.v3.ProxyProtocolUpstreamTransport",
       false},
      {"TypedStructTransportSocket",
       [](Cluster& c) {
         xds::type::v3::TypedStruct typed_struct;
         typed_struct.set_type_url("type.googleapis.com/"
                                   "envoy.extensions.transport_sockets.proxy_protocol.v3."
                                   "ProxyProtocolUpstreamTransport");
         auto* transport_socket = c.mutable_transport_socket();
         transport_socket->set_name("envoy.transport_sockets.upstream_proxy_protocol");
         std::ignore = transport_socket->mutable_typed_config()->PackFrom(typed_struct);
       },
       "must use a raw_buffer or tls transport socket, not "
       "envoy.extensions.transport_sockets.proxy_protocol.v3.ProxyProtocolUpstreamTransport",
       false},
      {"TcpUpstreamConfig",
       [](Cluster& c) {
         auto* upstream_config = c.mutable_upstream_config();
         upstream_config->set_name("envoy.upstreams.http.tcp");
         upstream_config->mutable_typed_config()->set_type_url(
             "type.googleapis.com/envoy.extensions.upstreams.http.tcp.v3.TcpConnectionPoolProto");
       },
       "must use the generic or http upstream_config, not "
       "envoy.extensions.upstreams.http.tcp.v3.TcpConnectionPoolProto"},
      {"UpstreamBindConfigSourceAddress",
       [](Cluster& c) {
         auto* source = c.mutable_upstream_bind_config()->mutable_source_address();
         source->set_address("127.0.0.1");
         source->set_port_value(0);
       },
       "must not bind a source address or set a local_address_selector"},
      {"UpstreamBindConfigLocalAddressSelector",
       [](Cluster& c) {
         auto* selector = c.mutable_upstream_bind_config()->mutable_local_address_selector();
         selector->set_name("selector");
         selector->mutable_typed_config()->set_type_url(
             "type.googleapis.com/envoy.config.upstream.local_address_selector.v3."
             "DefaultLocalAddressSelector");
       },
       "must not bind a source address or set a local_address_selector"},
      {"OtherProtocolOptions",
       [](Cluster& c) {
         std::ignore =
             (*c.mutable_typed_extension_protocol_options())
                 ["envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions"]
                     .PackFrom(envoy::extensions::upstreams::tcp::v3::TcpProtocolOptions());
       },
       "must set only the http and reverse tunnel codec protocol options, not "
       "envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions"},
      {"LegacyHttpProtocolOptionsName",
       [](Cluster& c) {
         // Envoy parses options under this name and reads none of them.
         auto& options = *c.mutable_typed_extension_protocol_options();
         options["envoy.upstreams.http.http_protocol_options"] =
             options["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"];
       },
       "must set only the http and reverse tunnel codec protocol options, not "
       "envoy.upstreams.http.http_protocol_options"},
      {"OtherProtocolOptionsNamingAnAcceptedType",
       [](Cluster& c) {
         // The key picks the factory, so an accepted type under another key is refused.
         (*c.mutable_typed_extension_protocol_options())
             ["envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions"]
                 .set_type_url("type.googleapis.com/"
                               "envoy.extensions.upstreams.http.v3.HttpProtocolOptions");
       },
       "must set only the http and reverse tunnel codec protocol options, not "
       "envoy.extensions.upstreams.tcp.v3.TcpProtocolOptions"},
      {"DeprecatedMaxConnectionDuration",
       [](Cluster& c) {
         useDeprecatedProtocolOptions(c);
         c.mutable_common_http_protocol_options()->mutable_max_connection_duration()->set_seconds(
             60);
       },
       "must not set max_connection_duration"},
      {"DeprecatedAutoSni",
       [](Cluster& c) {
         useDeprecatedProtocolOptions(c);
         c.mutable_upstream_http_protocol_options()->set_auto_sni(true);
       },
       "must not set auto_sni, override_auto_sni_header or auto_san_validation"},
  };
}

// A connection binds its source address before its connect, and binding a connected tunnel
// fails, so a bind config the cluster inherits from the bootstrap is refused too.
TEST_F(ReverseConnectionClusterTest, OnboardingRefusesABootstrapBindConfigWithASourceAddress) {
  setupUpstreamExtension();
  envoy::config::core::v3::BindConfig bind_config;
  bind_config.add_socket_options()->set_int_value(1);
  server_context_.cluster_manager_.bind_config_ = bind_config;
  EXPECT_OK(loadStatus(onboardingCluster()));

  bind_config.mutable_source_address()->set_address("127.0.0.1");
  server_context_.cluster_manager_.bind_config_ = bind_config;
  EXPECT_EQ(loadStatus(onboardingCluster()).message(),
            "reverse connection cluster 'name' sets onboarding, so it must not bind a source "
            "address or set a local_address_selector");

  // The cluster's own bind config overrides the bootstrap's.
  auto own_bind_config = onboardingCluster();
  own_bind_config.mutable_upstream_bind_config()->add_socket_options()->set_int_value(1);
  EXPECT_OK(loadStatus(own_bind_config));
}

TEST_F(ReverseConnectionClusterTest, OnboardingClusterLoads) {
  setupUpstreamExtension();
  EXPECT_OK(loadStatus(onboardingCluster()));

  auto deprecated = onboardingCluster();
  useDeprecatedProtocolOptions(deprecated);
  EXPECT_OK(loadStatus(deprecated));

  auto explicit_ratios = onboardingCluster();
  explicit_ratios.mutable_preconnect_policy()->mutable_per_upstream_preconnect_ratio()->set_value(
      1);
  explicit_ratios.mutable_preconnect_policy()->mutable_predictive_preconnect_ratio()->set_value(1);
  EXPECT_OK(loadStatus(explicit_ratios));

  auto tls = onboardingCluster();
  useTlsTransportSocket(tls);
  EXPECT_OK(loadStatus(tls));

  auto raw_buffer = onboardingCluster();
  raw_buffer.mutable_transport_socket()->set_name("envoy.transport_sockets.raw_buffer");
  std::ignore = raw_buffer.mutable_transport_socket()->mutable_typed_config()->PackFrom(
      envoy::extensions::transport_sockets::raw_buffer::v3::RawBuffer());
  EXPECT_OK(loadStatus(raw_buffer));

  // A transport socket wrapped in a TypedStruct is read by the type it wraps.
  auto wrapped_raw_buffer = onboardingCluster();
  xds::type::v3::TypedStruct typed_struct;
  typed_struct.set_type_url(
      "type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer");
  wrapped_raw_buffer.mutable_transport_socket()->set_name("envoy.transport_sockets.raw_buffer");
  std::ignore =
      wrapped_raw_buffer.mutable_transport_socket()->mutable_typed_config()->PackFrom(typed_struct);
  EXPECT_OK(loadStatus(wrapped_raw_buffer));

  // The reverse tunnel codec is reviewed for onboarding, its drain included.
  auto drain_codec = onboardingCluster();
  envoy::extensions::upstreams::http::reverse_tunnel::v3::ReverseTunnelUpstreamCodecOptions
      codec_options;
  codec_options.set_enable_drain_with_goaway(true);
  std::ignore =
      (*drain_codec.mutable_typed_extension_protocol_options())
          ["envoy.extensions.upstreams.http.reverse_tunnel.v3.ReverseTunnelUpstreamCodecOptions"]
              .PackFrom(codec_options);
  EXPECT_OK(loadStatus(drain_codec));

  // Both upstream factories hand a request that is not CONNECT to the HTTP pool.
  for (const std::string& type :
       {std::string(envoy::extensions::upstreams::http::generic::v3::GenericConnectionPoolProto::
                        descriptor()
                            ->full_name()),
        std::string(
            envoy::extensions::upstreams::http::http::v3::HttpConnectionPoolProto::descriptor()
                ->full_name())}) {
    auto upstream_config = onboardingCluster();
    upstream_config.mutable_upstream_config()->set_name("upstream");
    upstream_config.mutable_upstream_config()->mutable_typed_config()->set_type_url(
        absl::StrCat("type.googleapis.com/", type));
    EXPECT_OK(loadStatus(upstream_config)) << type;
  }
}

// The protocol checks read the resolved features, so a feature set no config produces today, such
// as HTTP/2 with HTTP/3, is refused too.
TEST_F(ReverseConnectionClusterTest, OnboardingRefusesEveryProtocolButExplicitHttp2) {
  using Features = Upstream::ClusterInfo::Features;
  NiceMock<Upstream::MockClusterInfo> info;
  const std::vector<std::pair<uint64_t, std::string>> cases = {
      {Features::HTTP2 | Features::USE_ALPN, "must not use auto_config"},
      {Features::HTTP2 | Features::HTTP3 | Features::USE_ALPN, "must not use auto_config"},
      {Features::HTTP2 | Features::HTTP3, "must use explicit HTTP/2"},
      {Features::HTTP3, "must use explicit HTTP/2"},
      {Features::HTTP2 | Features::USE_DOWNSTREAM_PROTOCOL, "must use explicit HTTP/2"},
      {0, "must use explicit HTTP/2"},
      // A feature bit added later is refused until someone reviews it for onboarding.
      {Features::HTTP2 | (Features::HTTP3 << 1), "must use explicit HTTP/2"},
      // The protocol check passes, and the mock's protocol options have no keepalive.
      {Features::HTTP2 | Features::CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE,
       "needs an HTTP/2 connection_keepalive interval of at least 1s"},
  };
  for (const auto& [features, reason] : cases) {
    ON_CALL(info, features()).WillByDefault(Return(features));
    EXPECT_EQ(validateOnboardingInfo(onboardingCluster(), info).message(),
              absl::StrCat("reverse connection cluster 'name' sets onboarding, so it ", reason))
        << features;
  }
}

// The onboarding checks were reviewed against every field of these messages, the cluster, its typed
// HTTP protocol options, the nested messages whose fields the checks read, other than the transport
// socket and upstream config, which are checked by type, and the accepted codec and upstream
// connection options, whose own nested messages hold no connection lifetime. A field added to any
// of them fails this test until someone decides whether it splits, drains, retires or evicts the
// pool onboarding fills or closes its connections, refuses it in validateOnboardingProto() or
// validateOnboardingInfo() if so, and adds it here.
TEST(ReverseConnectionOnboardingFieldsTest, OnboardingChecksCoverEveryReviewedField) {
  constexpr absl::string_view kClassifyNewField =
      "classify the new field for reverse connection onboarding, as the comment above says";
  const auto field_names = [](const Protobuf::Descriptor& descriptor) {
    std::set<std::string> names;
    for (int i = 0; i < descriptor.field_count(); ++i) {
      names.insert(std::string(descriptor.field(i)->name()));
    }
    return names;
  };
  const std::set<std::string> reviewed_cluster_fields = {
      "alt_stat_name",
      "circuit_breakers",
      "cleanup_interval",
      "close_connections_on_host_health_failure",
      "cluster_type",
      "common_http_protocol_options",
      "common_lb_config",
      "connect_timeout",
      "connection_pool_per_downstream_connection",
      "dns_failure_refresh_rate",
      "dns_jitter",
      "dns_lookup_family",
      "dns_refresh_rate",
      "dns_resolution_config",
      "dns_resolvers",
      "eds_cluster_config",
      "filters",
      "health_checks",
      "http2_protocol_options",
      "http_protocol_options",
      "ignore_health_on_host_removal",
      "lb_policy",
      "lb_subset_config",
      "least_request_lb_config",
      "load_assignment",
      "load_balancing_policy",
      "lrs_report_endpoint_metrics",
      "lrs_server",
      "maglev_lb_config",
      "max_requests_per_connection",
      "metadata",
      "name",
      "original_dst_lb_config",
      "outlier_detection",
      "per_connection_buffer_high_watermark_timeout",
      "per_connection_buffer_limit_bytes",
      "preconnect_policy",
      "protocol_selection",
      "queuing_policies",
      "respect_dns_ttl",
      "ring_hash_lb_config",
      "round_robin_lb_config",
      "stats_matcher",
      "track_cluster_stats",
      "track_timeout_budgets",
      "transport_socket",
      "transport_socket_matcher",
      "transport_socket_matches",
      "type",
      "typed_dns_resolver_config",
      "typed_extension_protocol_options",
      "upstream_bind_config",
      "upstream_config",
      "upstream_connection_options",
      "upstream_http_protocol_options",
      "use_tcp_for_dns_lookups",
      "wait_for_warm_on_init",
  };
  const std::set<std::string> reviewed_http_protocol_options_fields = {
      "auto_config",
      "common_http_protocol_options",
      "explicit_http_config",
      "hash_policy",
      "header_validation_config",
      "http_filters",
      "outlier_detection",
      "request_mirror_policies",
      "retry_policy",
      "upstream_http_protocol_options",
      "use_downstream_protocol_config",
  };
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::Cluster::descriptor()),
              testing::ContainerEq(reviewed_cluster_fields))
      << kClassifyNewField;
  EXPECT_THAT(
      field_names(*envoy::extensions::upstreams::http::v3::HttpProtocolOptions::descriptor()),
      testing::ContainerEq(reviewed_http_protocol_options_fields))
      << kClassifyNewField;

  const std::set<std::string> reviewed_common_http_protocol_options_fields = {
      "headers_with_underscores_action", "idle_timeout",        "max_connection_duration",
      "max_connection_duration_jitter",  "max_headers_count",   "max_requests_per_connection",
      "max_response_headers_kb",         "max_stream_duration",
  };
  const std::set<std::string> reviewed_upstream_http_protocol_options_fields = {
      "auto_san_validation",
      "auto_sni",
      "override_auto_sni_header",
  };
  const std::set<std::string> reviewed_thresholds_fields = {
      "max_connection_pools", "max_connections", "max_pending_requests", "max_requests",
      "max_retries",          "priority",        "retry_budget",         "track_remaining",
  };
  const std::set<std::string> reviewed_preconnect_policy_fields = {
      "per_upstream_preconnect_ratio",
      "preconnect_enabled_metadata",
      "predictive_preconnect_ratio",
  };
  const std::set<std::string> reviewed_common_lb_config_fields = {
      "close_connections_on_host_set_change",
      "consistent_hashing_lb_config",
      "healthy_panic_threshold",
      "ignore_new_hosts_until_first_hc",
      "locality_weighted_lb_config",
      "override_host_status",
      "update_merge_window",
      "zone_aware_lb_config",
  };
  const std::set<std::string> reviewed_http2_protocol_options_fields = {
      "allow_connect",
      "allow_metadata",
      "connection_keepalive",
      "custom_settings_parameters",
      "disallow_obs_text",
      "enable_huffman_encoding",
      "hpack_table_size",
      "initial_connection_window_size",
      "initial_stream_window_size",
      "max_concurrent_streams",
      "max_consecutive_inbound_frames_with_empty_payload",
      "max_header_field_size_kb",
      "max_inbound_priority_frames_per_stream",
      "max_inbound_window_update_frames_per_data_frame_sent",
      "max_metadata_size",
      "max_outbound_control_frames",
      "max_outbound_frames",
      "override_stream_error_on_invalid_http_message",
      "stream_error_on_invalid_http_messaging",
      "stream_reset_burst",
      "stream_reset_rate",
      "use_oghttp2_codec",
  };
  const std::set<std::string> reviewed_keepalive_settings_fields = {
      "connection_idle_interval",
      "interval",
      "interval_jitter",
      "timeout",
  };
  const std::set<std::string> reviewed_upstream_connection_options_fields = {
      "happy_eyeballs_config",
      "set_local_interface_name_on_upstream_connections",
      "tcp_keepalive",
  };
  const std::set<std::string> reviewed_reverse_tunnel_codec_fields = {"enable_drain_with_goaway"};
  const std::set<std::string> reviewed_bind_config_fields = {
      "additional_source_addresses", "extra_source_addresses", "freebind",
      "local_address_selector",      "socket_options",         "source_address",
      "validate_network_namespaces",
  };
  const std::set<std::string> reviewed_circuit_breakers_fields = {
      "per_host_thresholds",
      "thresholds",
  };
  EXPECT_THAT(field_names(*envoy::config::core::v3::HttpProtocolOptions::descriptor()),
              testing::ContainerEq(reviewed_common_http_protocol_options_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::core::v3::UpstreamHttpProtocolOptions::descriptor()),
              testing::ContainerEq(reviewed_upstream_http_protocol_options_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::CircuitBreakers::Thresholds::descriptor()),
              testing::ContainerEq(reviewed_thresholds_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::Cluster::PreconnectPolicy::descriptor()),
              testing::ContainerEq(reviewed_preconnect_policy_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::Cluster::CommonLbConfig::descriptor()),
              testing::ContainerEq(reviewed_common_lb_config_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::CircuitBreakers::descriptor()),
              testing::ContainerEq(reviewed_circuit_breakers_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::core::v3::Http2ProtocolOptions::descriptor()),
              testing::ContainerEq(reviewed_http2_protocol_options_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::core::v3::KeepaliveSettings::descriptor()),
              testing::ContainerEq(reviewed_keepalive_settings_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::core::v3::BindConfig::descriptor()),
              testing::ContainerEq(reviewed_bind_config_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::config::cluster::v3::UpstreamConnectionOptions::descriptor()),
              testing::ContainerEq(reviewed_upstream_connection_options_fields))
      << kClassifyNewField;
  EXPECT_THAT(field_names(*envoy::extensions::upstreams::http::reverse_tunnel::v3::
                              ReverseTunnelUpstreamCodecOptions::descriptor()),
              testing::ContainerEq(reviewed_reverse_tunnel_codec_fields))
      << kClassifyNewField;
}

TEST_F(ReverseConnectionClusterTest, EachOnboardingInvariantFailsToLoad) {
  setupUpstreamExtension();
  for (const OnboardingRefusal& refusal : onboardingRefusals()) {
    auto cluster_config = onboardingCluster();
    refusal.mutate(cluster_config);
    const absl::Status status = loadStatus(cluster_config);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument) << refusal.name;
    EXPECT_EQ(
        status.message(),
        absl::StrCat("reverse connection cluster 'name' sets onboarding, so it ", refusal.reason))
        << refusal.name;

    if (!refusal.loads_without_onboarding) {
      continue;
    }
    // The same shape loads without the opt-in.
    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
        rev_con_config;
    ASSERT_TRUE(cluster_config.cluster_type().typed_config().UnpackTo(&rev_con_config));
    rev_con_config.set_onboarding(false);
    std::ignore =
        cluster_config.mutable_cluster_type()->mutable_typed_config()->PackFrom(rev_con_config);
    EXPECT_OK(loadStatus(cluster_config)) << refusal.name;
  }
}

} // namespace
} // namespace ReverseConnection
} // namespace Extensions
} // namespace Envoy
