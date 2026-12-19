#include <memory>

#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"

#include "source/common/common/assert.h"
#include "source/common/network/socket_interface.h"
#include "source/common/network/utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/reverse_tunnel_reporting_service/reporter.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "fmt/format.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

using testing::HasSubstr;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

class ReverseTunnelAcceptorExtensionTest : public testing::Test {
protected:
  ReverseTunnelAcceptorExtensionTest() {
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    config_.set_stat_prefix("reverse_connections");
    // Enable detailed stats for tests that need per-node/cluster stats.
    config_.set_enable_detailed_stats(true);
    socket_interface_ = std::make_unique<ReverseTunnelAcceptor>(context_);
    extension_ =
        std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  }

  void setupThreadLocalSlot() {
    thread_local_registry_ = std::make_shared<UpstreamSocketThreadLocal>(dispatcher_, *extension_);
    tls_slot_ = ThreadLocal::TypedSlot<UpstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);
    tls_slot_->set([registry = thread_local_registry_](Event::Dispatcher&) { return registry; });
    extension_->tls_slot_ = std::move(tls_slot_);
    extension_->socket_interface_->extension_ = extension_.get();
  }

  void setupAnotherThreadLocalSlot() {
    another_thread_local_registry_ =
        std::make_shared<UpstreamSocketThreadLocal>(another_dispatcher_, *extension_);
  }

  ReverseTunnelAcceptor& globalAcceptor() {
    auto* socket_if =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    RELEASE_ASSERT(socket_if, "");
    auto* acceptor =
        dynamic_cast<ReverseTunnelAcceptor*>(const_cast<Network::SocketInterface*>(socket_if));
    RELEASE_ASSERT(acceptor, "");
    return *acceptor;
  }

  void TearDown() override {
    tls_slot_.reset();
    thread_local_registry_.reset();
    extension_.reset();
    socket_interface_.reset();
  }

  auto getConfigWithReporter() {
    envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
        UpstreamReverseConnectionSocketInterface custom_config;

    auto* reporter_config = custom_config.mutable_reporter_config();
    reporter_config->set_name(MOCK_REPORTER);
    std::ignore = reporter_config->mutable_typed_config()->PackFrom(Protobuf::StringValue{});

    return custom_config;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Server::MockInstance> server_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<ReverseTunnelAcceptorExtension> extension_;

  std::unique_ptr<ThreadLocal::TypedSlot<UpstreamSocketThreadLocal>> tls_slot_;
  std::shared_ptr<UpstreamSocketThreadLocal> thread_local_registry_;

  NiceMock<Event::MockDispatcher> another_dispatcher_{"worker_1"};
  std::shared_ptr<UpstreamSocketThreadLocal> another_thread_local_registry_;
  ReverseTunnelAcceptorExtension* saved_global_extension_{nullptr};

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);
};

TEST_F(ReverseTunnelAcceptorExtensionTest, InitializeWithDefaultStatPrefix) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface empty_config;

  auto extension_with_default =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, empty_config);

  EXPECT_EQ(extension_with_default->statPrefix(), "reverse_tunnel_acceptor");
}

TEST_F(ReverseTunnelAcceptorExtensionTest, InitializeWithCustomStatPrefix) {
  EXPECT_EQ(extension_->statPrefix(), "reverse_connections");
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IdleCloseCountersCreatedAtZero) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface empty_config;
  auto default_prefix_extension =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, empty_config);

  // The names operators read, spelled out rather than built from the close reason constants.
  std::vector<std::string> expected;
  for (absl::string_view prefix : {"reverse_connections", "reverse_tunnel_acceptor"}) {
    for (absl::string_view reason :
         {"idle_peer_close", "idle_read_error", "idle_ping_write_failure", "idle_ping_timeout",
          "idle_unexpected_data"}) {
      expected.push_back(absl::StrCat("test_scope.", prefix, ".idle_close.", reason));
    }
  }

  std::vector<std::string> idle_close_counters;
  for (const auto& counter : stats_store_.counters()) {
    if (absl::StrContains(counter->name(), ".idle_close.")) {
      idle_close_counters.push_back(counter->name());
      EXPECT_EQ(counter->value(), 0) << counter->name();
    }
  }
  EXPECT_THAT(idle_close_counters, testing::UnorderedElementsAreArray(expected));
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetStatsScope) {
  EXPECT_EQ(&extension_->getStatsScope(), stats_scope_.get());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, OnWorkerThreadInitialized) {
  extension_->onWorkerThreadInitialized();
  auto* registry = extension_->getLocalRegistry();
  EXPECT_NE(registry, nullptr);

  extension_->onServerInitialized(server_);
  EXPECT_EQ(extension_->getLocalRegistry(), registry);
  EXPECT_EQ(socket_interface_->getExtension(), extension_.get());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, DestructorClearsSocketInterfaceExtension) {
  auto socket_interface = std::make_unique<ReverseTunnelAcceptor>(context_);
  auto extension =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface, context_, config_);
  EXPECT_EQ(socket_interface->getExtension(), extension.get());
  extension.reset();
  EXPECT_EQ(socket_interface->getExtension(), nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, OnServerInitializedSetsExtensionReference) {
  extension_->onServerInitialized(server_);
  EXPECT_EQ(socket_interface_->getExtension(), extension_.get());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetLocalRegistryBeforeInitialization) {
  EXPECT_EQ(extension_->getLocalRegistry(), nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetLocalRegistryAfterInitialization) {
  setupThreadLocalSlot();

  auto* registry = extension_->getLocalRegistry();
  EXPECT_NE(registry, nullptr);

  auto* socket_manager = registry->socketManager();
  EXPECT_NE(socket_manager, nullptr);
  EXPECT_EQ(socket_manager->getUpstreamExtension(), extension_.get());

  const auto* const_registry = extension_->getLocalRegistry();
  EXPECT_NE(const_registry, nullptr);

  const auto* const_socket_manager = const_registry->socketManager();
  EXPECT_NE(const_socket_manager, nullptr);
  EXPECT_EQ(const_socket_manager->getUpstreamExtension(), extension_.get());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetPerWorkerStatMapSingleThread) {
  setupThreadLocalSlot();

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", true, false);
  extension_->updateConnectionStats("node2", "cluster2", true, false);

  auto stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node1"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node2"], 2);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster2"], 2);

  for (const auto& [stat_name, value] : stat_map) {
    EXPECT_THAT(stat_name, HasSubstr("worker_0"));
  }

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node1", "cluster1", true, false);

  stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node1"], 3);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1"], 3);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node2"], 2);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster2"], 2);

  extension_->updateConnectionStats("node1", "cluster1", false, false);
  extension_->updateConnectionStats("node2", "cluster2", false, false);
  extension_->updateConnectionStats("node2", "cluster2", false, false);

  stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node1"], 2);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1"], 2);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.node.node2"], 0);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster2"], 0);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, UpdateConnectionStatsWithDetailedStatsDisabled) {
  // Create an extension with detailed stats disabled.
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface no_stats_config;
  no_stats_config.set_stat_prefix("reverse_connections");
  no_stats_config.set_enable_detailed_stats(false);

  auto no_stats_extension = std::make_unique<ReverseTunnelAcceptorExtension>(
      *socket_interface_, context_, no_stats_config);

  // Call onServerInitialized to set up the extension reference properly.
  no_stats_extension->onServerInitialized(server_);

  // Set up thread local slot so aggregate metrics can be initialized.
  auto no_stats_registry =
      std::make_shared<UpstreamSocketThreadLocal>(dispatcher_, *no_stats_extension);
  auto no_stats_tls_slot =
      ThreadLocal::TypedSlot<UpstreamSocketThreadLocal>::makeUnique(thread_local_);
  thread_local_.setDispatcher(&dispatcher_);
  no_stats_tls_slot->set([registry = no_stats_registry](Event::Dispatcher&) { return registry; });
  no_stats_extension->setTestOnlyTLSRegistry(std::move(no_stats_tls_slot));

  // Update connection stats - should not create detailed stats, but aggregate metrics should work.
  no_stats_extension->updateConnectionStats("node1", "cluster1", true);
  no_stats_extension->updateConnectionStats("node2", "cluster2", true);
  no_stats_extension->updateConnectionStats("node3", "cluster3", true);

  // Verify no detailed stats were created by checking cross-worker stat map.
  auto cross_worker_stat_map = no_stats_extension->getCrossWorkerStatMap();
  EXPECT_TRUE(cross_worker_stat_map.empty());

  // Verify no detailed per-worker stats were created by checking per-worker stat map.
  auto per_worker_stat_map = no_stats_extension->getPerWorkerStatMap();
  EXPECT_TRUE(per_worker_stat_map.empty());

  // Verify that aggregate metrics are present even when detailed stats are disabled.
  auto& stats_store = no_stats_extension->getStatsScope();
  uint64_t total_clusters_value = 0;
  uint64_t total_nodes_value = 0;
  Stats::IterateFn<Stats::Gauge> gauge_callback =
      [&total_clusters_value,
       &total_nodes_value](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    if (gauge_name.find(".total_clusters") != std::string::npos && gauge->used()) {
      total_clusters_value = gauge->value();
    }
    if (gauge_name.find(".total_nodes") != std::string::npos && gauge->used()) {
      total_nodes_value = gauge->value();
    }
    return true;
  };
  stats_store.iterate(gauge_callback);
  EXPECT_EQ(total_clusters_value, 3); // 3 unique clusters
  EXPECT_EQ(total_nodes_value, 3);    // 3 unique nodes

  // Verify that the stats store doesn't have any detailed stats gauges.
  bool found_detailed_stats = false;
  Stats::IterateFn<Stats::Gauge> detailed_stats_callback =
      [&found_detailed_stats](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    // Check if any detailed stats were created (nodes. or clusters. or worker_.node. or
    // worker_.cluster.).
    if ((gauge_name.find(".nodes.") != std::string::npos ||
         gauge_name.find(".clusters.") != std::string::npos ||
         (gauge_name.find(".worker_") != std::string::npos &&
          (gauge_name.find(".node.") != std::string::npos ||
           gauge_name.find(".cluster.") != std::string::npos))) &&
        gauge->used()) {
      found_detailed_stats = true;
      return false; // Stop iteration
    }
    return true;
  };
  stats_store.iterate(detailed_stats_callback);
  EXPECT_FALSE(found_detailed_stats);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, TenantScopedStatsCreated) {
  setupThreadLocalSlot();

  const std::string node_id =
      ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a", "node1");
  const std::string cluster_id =
      ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a",
                                                                               "cluster1");

  extension_->updateConnectionStats(node_id, cluster_id, true, true);

  auto base_node_gauge =
      TestUtility::findGauge(stats_store_, "test_scope.reverse_connections.nodes.node1");
  ASSERT_NE(nullptr, base_node_gauge);
  EXPECT_EQ(1, base_node_gauge->value());

  auto base_cluster_gauge =
      TestUtility::findGauge(stats_store_, "test_scope.reverse_connections.clusters.cluster1");
  ASSERT_NE(nullptr, base_cluster_gauge);
  EXPECT_EQ(1, base_cluster_gauge->value());

  auto tenant_node_gauge = TestUtility::findGauge(
      stats_store_, "test_scope.reverse_connections.tenants.tenant-a.nodes.node1");
  ASSERT_NE(nullptr, tenant_node_gauge);
  EXPECT_EQ(1, tenant_node_gauge->value());

  auto tenant_cluster_gauge = TestUtility::findGauge(
      stats_store_, "test_scope.reverse_connections.tenants.tenant-a.clusters.cluster1");
  ASSERT_NE(nullptr, tenant_cluster_gauge);
  EXPECT_EQ(1, tenant_cluster_gauge->value());

  extension_->updateConnectionStats(node_id, cluster_id, false, true);
  EXPECT_EQ(0, tenant_node_gauge->value());
  EXPECT_EQ(0, tenant_cluster_gauge->value());
  EXPECT_EQ(0, base_node_gauge->value());
  EXPECT_EQ(0, base_cluster_gauge->value());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetCrossWorkerStatMapMultiThread) {
  setupThreadLocalSlot();
  setupAnotherThreadLocalSlot();

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", true, false);

  auto original_registry = thread_local_registry_;
  thread_local_registry_ = another_thread_local_registry_;

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node3", "cluster3", true, false);

  thread_local_registry_ = original_registry;

  auto stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node1"], 3);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node2"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node3"], 1);

  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster1"], 3);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster2"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster3"], 1);

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", false, false);

  stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node1"], 4);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster1"], 4);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node2"], 0);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster2"], 0);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.nodes.node3"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.clusters.cluster3"], 1);

  extension_->updateConnectionStats("node1", "cluster1", false, false);

  auto per_worker_stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(per_worker_stat_map["test_scope.reverse_connections.worker_0.node.node1"], 3);
  EXPECT_EQ(per_worker_stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1"], 3);

  extension_->updateConnectionStats("node2", "cluster2", false, false);

  auto cross_worker_stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(cross_worker_stat_map["test_scope.reverse_connections.clusters.cluster2"], 0);

  per_worker_stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(per_worker_stat_map["test_scope.reverse_connections.worker_0.node.node2"], 0);
  EXPECT_EQ(per_worker_stat_map["test_scope.reverse_connections.worker_0.cluster.cluster2"], 0);

  thread_local_registry_ = another_thread_local_registry_;

  extension_->updateConnectionStats("node1", "cluster1", false, false);
  extension_->updateConnectionStats("node3", "cluster3", false, false);

  auto worker1_stat_map = extension_->getPerWorkerStatMap();

  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.node.node1"], 0);
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.cluster.cluster1"], 0);
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.node.node3"], 0);
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.cluster.cluster3"], 0);

  thread_local_registry_ = original_registry;
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetConnectionStatsSyncMultiThread) {
  setupThreadLocalSlot();
  setupAnotherThreadLocalSlot();

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", true, false);

  auto original_registry = thread_local_registry_;
  thread_local_registry_ = another_thread_local_registry_;

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node3", "cluster3", true, false);

  thread_local_registry_ = original_registry;

  auto result = extension_->getConnectionStatsSync();
  auto& [connected_nodes, accepted_connections] = result;

  EXPECT_FALSE(connected_nodes.empty() || accepted_connections.empty());

  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "node1") !=
              connected_nodes.end());
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "node2") !=
              connected_nodes.end());
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "node3") !=
              connected_nodes.end());

  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster1") !=
              accepted_connections.end());
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster2") !=
              accepted_connections.end());
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster3") !=
              accepted_connections.end());

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", false, false);

  result = extension_->getConnectionStatsSync();
  auto& [updated_connected_nodes, updated_accepted_connections] = result;

  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "node2") ==
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster2") == updated_accepted_connections.end());

  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "node1") !=
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "node3") !=
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster1") != updated_accepted_connections.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster3") != updated_accepted_connections.end());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetConnectionStatsSyncTimeout) {
  auto result = extension_->getConnectionStatsSync(std::chrono::milliseconds(1));

  auto& [connected_nodes, accepted_connections] = result;
  EXPECT_TRUE(connected_nodes.empty());
  EXPECT_TRUE(accepted_connections.empty());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IpFamilySupportIPv4) {
  EXPECT_TRUE(socket_interface_->ipFamilySupported(AF_INET));
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IpFamilySupportIPv6) {
  EXPECT_TRUE(socket_interface_->ipFamilySupported(AF_INET6));
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IpFamilySupportUnknown) {
  EXPECT_FALSE(socket_interface_->ipFamilySupported(AF_UNIX));
  EXPECT_FALSE(socket_interface_->ipFamilySupported(-1));
}

TEST_F(ReverseTunnelAcceptorExtensionTest, ExtensionNotInitialized) {
  ReverseTunnelAcceptor acceptor(context_);
  auto registry = acceptor.getLocalRegistry();
  EXPECT_EQ(registry, nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, CreateEmptyConfigProto) {
  auto proto = socket_interface_->createEmptyConfigProto();
  EXPECT_NE(proto, nullptr);

  auto* typed_proto = Protobuf::DynamicCastMessage<
      envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
          UpstreamReverseConnectionSocketInterface>(proto.get());
  EXPECT_NE(typed_proto, nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, MissThresholdOneMarksDeadOnFirstInvalidPing) {
  // Recreate extension_ with threshold = 1.
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface cfg;
  cfg.set_stat_prefix("test_prefix");
  cfg.mutable_ping_failure_threshold()->set_value(1);
  extension_ = std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, cfg);

  // Provide dispatcher to thread local and set expectations for timers/file events.
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());

  // Use helper to install TLS registry for the (recreated) extension_.
  setupThreadLocalSlot();

  // Get the registry and socket manager back through the API and apply threshold.
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);
  auto* socket_manager = registry->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMissThreshold(extension_->pingFailureThreshold());

  // Create a mock socket with FD and addresses.
  auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(123));
  EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
  socket->io_handle_ = std::move(io_handle);

  auto local_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000);
  auto remote_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10001);
  socket->connection_info_provider_->setLocalAddress(local_address);
  socket->connection_info_provider_->setRemoteAddress(remote_address);

  const std::string node_id = "n1";
  const std::string cluster_id = "c1";
  socket_manager->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                      std::chrono::seconds(30), false);

  // Simulate an invalid ping response (not RPING). With threshold=1, one miss should kill it.
  NiceMock<Network::MockIoHandle> mock_read_handle;
  EXPECT_CALL(mock_read_handle, fdDoNotUse()).WillRepeatedly(testing::Return(123));
  EXPECT_CALL(mock_read_handle, read(testing::_, testing::_))
      .WillOnce([](Buffer::Instance& buffer, std::optional<uint64_t>) {
        buffer.add("XXXXX"); // 5 bytes, not RPING
        return Api::IoCallUint64Result{5, Api::IoError::none()};
      });

  socket_manager->onPingResponse(mock_read_handle);

  // With threshold=1, the socket should be marked dead immediately.
  auto retrieved = socket_manager->getConnectionSocket(node_id);
  EXPECT_EQ(retrieved, nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeFollowsTheIdlePool) {
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  setupThreadLocalSlot();
  auto* socket_manager = extension_->getLocalRegistry()->socketManager();
  const auto add_socket = [socket_manager](int fd, const std::string& cluster,
                                           const std::string& node = "n1",
                                           const std::string& tenant = "") {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000 + fd));
    socket_manager->addConnectionSocket(node, cluster, std::move(socket), std::chrono::seconds(30),
                                        false /* rebalanced */, tenant);
  };
  const auto idle_gauge = [this](const std::string& cluster) {
    return TestUtility::findGauge(
        stats_store_, "test_scope.reverse_connections.worker_0.idle.cluster." + cluster);
  };
  const auto idle = [&](const std::string& cluster) { return idle_gauge(cluster)->value(); };

  // Node n1 registers its first socket under c1, then one under c2. Requests for c1 reach all of
  // n1's sockets and requests for c2 reach none, so every socket counts under c1.
  add_socket(201, "c1");
  add_socket(202, "c2");
  add_socket(203, "c1");
  add_socket(204, "c1");
  EXPECT_EQ(idle("c1"), 4);
  EXPECT_EQ(idle_gauge("c2"), nullptr);

  // A request takes the oldest idle socket, 201, then 202.
  ASSERT_NE(socket_manager->getConnectionSocket("n1"), nullptr);
  EXPECT_EQ(idle("c1"), 3);
  ASSERT_NE(socket_manager->getConnectionSocket("n1"), nullptr);
  EXPECT_EQ(idle("c1"), 2);

  // An idle socket dies.
  socket_manager->markSocketDead(203);
  EXPECT_EQ(idle("c1"), 1);

  // The taken socket closing leaves the idle count alone.
  socket_manager->markSocketDead(201);
  EXPECT_EQ(idle("c1"), 1);

  // The last idle socket dying leaves the gauge at 0.
  socket_manager->markSocketDead(204);
  EXPECT_EQ(idle("c1"), 0);

  // An idle socket registered under c2 dies, and its count leaves c1.
  add_socket(205, "c2");
  EXPECT_EQ(idle("c1"), 1);
  socket_manager->markSocketDead(205);
  EXPECT_EQ(idle("c1"), 0);
  EXPECT_EQ(idle_gauge("c2"), nullptr);
}

// Onboarding takes a socket out of the idle pool, so it leaves the idle gauge as a request's
// checkout does, under the node's first cluster, and its close later leaves the gauge alone.
TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeDropsAnOnboardedSocket) {
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  setupThreadLocalSlot();
  auto* socket_manager = extension_->getLocalRegistry()->socketManager();
  const auto add_socket = [socket_manager](int fd, const std::string& cluster) {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000 + fd));
    socket_manager->addConnectionSocket("n1", cluster, std::move(socket), std::chrono::seconds(30),
                                        false /* rebalanced */);
  };
  const auto idle_gauge = [this](const std::string& cluster) {
    return TestUtility::findGauge(
        stats_store_, "test_scope.reverse_connections.worker_0.idle.cluster." + cluster);
  };

  struct TakingOnboarding : public TunnelOnboarding {
    explicit TakingOnboarding(UpstreamSocketManager& manager) : manager_(manager) {}
    TunnelOnboardingResult onboardTunnel(const std::string& node_id) override {
      taken_ = manager_.takeOnboardingSocket(node_id);
      return TunnelOnboardingResult::Onboarded;
    }
    UpstreamSocketManager& manager_;
    Network::ConnectionSocketPtr taken_;
  };

  // n1 registers 401 under c1, then 402 under c2, so both count under c1.
  add_socket(401, "c1");
  add_socket(402, "c2");
  ASSERT_EQ(idle_gauge("c1")->value(), 2);

  TakingOnboarding onboarding(*socket_manager);
  ASSERT_EQ(socket_manager->onboardSocket(402, onboarding), TunnelOnboardingResult::Onboarded);
  ASSERT_NE(onboarding.taken_, nullptr);
  EXPECT_EQ(idle_gauge("c1")->value(), 1);
  EXPECT_EQ(idle_gauge("c2"), nullptr);

  // The onboarded socket closing leaves the idle count alone.
  socket_manager->markSocketDead(402);
  EXPECT_EQ(idle_gauge("c1")->value(), 1);
  socket_manager->markSocketDead(401);
  EXPECT_EQ(idle_gauge("c1")->value(), 0);
}

// Under tenant isolation onboarding takes the socket of the tenant-scoped node it names, and the
// cluster's one idle gauge drops by that socket alone.
TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeDropsAnOnboardedTenantSocket) {
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  setupThreadLocalSlot();
  auto* socket_manager = extension_->getLocalRegistry()->socketManager();
  socket_manager->setTenantIsolationEnabled(true);
  const auto add_socket = [socket_manager](int fd, const std::string& tenant) {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000 + fd));
    socket_manager->addConnectionSocket("n1", "c1", std::move(socket), std::chrono::seconds(30),
                                        false /* rebalanced */, tenant);
  };
  const auto idle = [this]() {
    return TestUtility::findGauge(stats_store_,
                                  "test_scope.reverse_connections.worker_0.idle.cluster.c1")
        ->value();
  };

  struct TakingOnboarding : public TunnelOnboarding {
    explicit TakingOnboarding(UpstreamSocketManager& manager) : manager_(manager) {}
    TunnelOnboardingResult onboardTunnel(const std::string& node_id) override {
      node_id_ = node_id;
      taken_ = manager_.takeOnboardingSocket(node_id);
      return TunnelOnboardingResult::Onboarded;
    }
    UpstreamSocketManager& manager_;
    std::string node_id_;
    Network::ConnectionSocketPtr taken_;
  };

  add_socket(411, "t1");
  add_socket(412, "t2");
  ASSERT_EQ(idle(), 2);

  TakingOnboarding onboarding(*socket_manager);
  ASSERT_EQ(socket_manager->onboardSocket(412, onboarding), TunnelOnboardingResult::Onboarded);
  EXPECT_EQ(onboarding.node_id_, ReverseConnectionUtility::buildTenantScopedIdentifier("t2", "n1"));
  ASSERT_NE(onboarding.taken_, nullptr);
  EXPECT_EQ(onboarding.taken_->ioHandle().fdDoNotUse(), 412);
  EXPECT_EQ(idle(), 1);

  // The onboarded socket closing leaves the other tenant's idle socket counted.
  socket_manager->markSocketDead(412);
  EXPECT_EQ(idle(), 1);
  socket_manager->markSocketDead(411);
  EXPECT_EQ(idle(), 0);
}

// A skip_detailed_stats socket never touches the per-cluster idle gauge, so ephemeral nodes do
// not create one gauge each, and a mixed node's count covers only its normal sockets.
TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeSkipsSkipDetailedStatsSockets) {
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  setupThreadLocalSlot();
  auto* socket_manager = extension_->getLocalRegistry()->socketManager();
  const auto add_socket = [socket_manager](int fd, const std::string& node, bool skip) {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000 + fd));
    socket_manager->addConnectionSocket(node, node, std::move(socket), std::chrono::seconds(30),
                                        true /* rebalanced */, "", "", "",
                                        false /* counted_for_rebalancing */, skip);
  };
  const auto idle_gauge = [this](const std::string& cluster) {
    return TestUtility::findGauge(
        stats_store_, "test_scope.reverse_connections.worker_0.idle.cluster." + cluster);
  };

  add_socket(301, "eph", true);
  add_socket(302, "eph", true);
  EXPECT_EQ(idle_gauge("eph"), nullptr);
  ASSERT_NE(socket_manager->getConnectionSocket("eph"), nullptr);
  socket_manager->markSocketDead(302);
  socket_manager->markSocketDead(301);
  EXPECT_EQ(idle_gauge("eph"), nullptr);

  add_socket(311, "mixed", true);
  add_socket(312, "mixed", false);
  add_socket(313, "mixed", true);
  EXPECT_EQ(idle_gauge("mixed")->value(), 1);
  // Taking or killing a skip socket leaves the normal socket's count at 1.
  ASSERT_NE(socket_manager->getConnectionSocket("mixed"), nullptr);
  EXPECT_EQ(idle_gauge("mixed")->value(), 1);
  socket_manager->markSocketDead(313);
  EXPECT_EQ(idle_gauge("mixed")->value(), 1);
  ASSERT_NE(socket_manager->getConnectionSocket("mixed"), nullptr);
  EXPECT_EQ(idle_gauge("mixed")->value(), 0);
  socket_manager->markSocketDead(311);
  socket_manager->markSocketDead(312);
  EXPECT_EQ(idle_gauge("mixed")->value(), 0);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeSumsTenantsOfACluster) {
  thread_local_.setDispatcher(&dispatcher_);
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  setupThreadLocalSlot();
  auto* socket_manager = extension_->getLocalRegistry()->socketManager();
  socket_manager->setTenantIsolationEnabled(true);
  const auto add_socket = [socket_manager](int fd, const std::string& tenant) {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 10000 + fd));
    socket_manager->addConnectionSocket("n1", "c1", std::move(socket), std::chrono::seconds(30),
                                        false /* rebalanced */, tenant);
  };
  const auto idle = [this]() {
    return TestUtility::findGauge(stats_store_,
                                  "test_scope.reverse_connections.worker_0.idle.cluster.c1")
        ->value();
  };

  // The same node and cluster under two tenants: one gauge for the cluster counts both.
  add_socket(301, "t1");
  add_socket(302, "t2");
  EXPECT_EQ(idle(), 2);

  // A request takes only its own tenant's socket.
  const std::string t1_node = ReverseConnectionUtility::buildTenantScopedIdentifier("t1", "n1");
  ASSERT_NE(socket_manager->getConnectionSocket(t1_node), nullptr);
  EXPECT_EQ(idle(), 1);
  EXPECT_EQ(socket_manager->getConnectionSocket(t1_node), nullptr);
  EXPECT_EQ(idle(), 1);

  // The other tenant's idle socket, its node's last, dies.
  socket_manager->markSocketDead(302);
  EXPECT_EQ(idle(), 0);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, IdleSocketGaugeNeedsDetailedStats) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface no_stats_config;
  no_stats_config.set_stat_prefix("reverse_connections");
  no_stats_config.set_enable_detailed_stats(false);
  auto no_stats_extension = std::make_unique<ReverseTunnelAcceptorExtension>(
      *socket_interface_, context_, no_stats_config);
  auto no_stats_registry =
      std::make_shared<UpstreamSocketThreadLocal>(dispatcher_, *no_stats_extension);
  auto no_stats_tls_slot =
      ThreadLocal::TypedSlot<UpstreamSocketThreadLocal>::makeUnique(thread_local_);
  thread_local_.setDispatcher(&dispatcher_);
  no_stats_tls_slot->set([registry = no_stats_registry](Event::Dispatcher&) { return registry; });
  no_stats_extension->setTestOnlyTLSRegistry(std::move(no_stats_tls_slot));

  no_stats_extension->updateIdleSocketStats("c1", true /* increment */);

  EXPECT_EQ(TestUtility::findGauge(stats_store_,
                                   "test_scope.reverse_connections.worker_0.idle.cluster.c1"),
            nullptr);
  EXPECT_TRUE(no_stats_registry->idle_socket_gauges_.empty());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, PingFailureThresholdConfiguration) {
  // Test default threshold value
  EXPECT_EQ(extension_->pingFailureThreshold(), 3); // Default threshold should be 3.

  // Create extension with custom threshold = 5
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface custom_config;
  custom_config.set_stat_prefix("test_custom");
  custom_config.mutable_ping_failure_threshold()->set_value(5);

  auto custom_extension =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, custom_config);

  EXPECT_EQ(custom_extension->pingFailureThreshold(), 5);

  // Test threshold = 1 (minimum value)
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface min_config;
  min_config.set_stat_prefix("test_min");
  min_config.mutable_ping_failure_threshold()->set_value(1);

  auto min_extension =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, min_config);

  EXPECT_EQ(min_extension->pingFailureThreshold(), 1);

  // Test very high threshold
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface max_config;
  max_config.set_stat_prefix("test_max");
  max_config.mutable_ping_failure_threshold()->set_value(100);

  auto max_extension =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, max_config);

  EXPECT_EQ(max_extension->pingFailureThreshold(), 100);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, FactoryName) {
  EXPECT_EQ(socket_interface_->name(), "envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
}

TEST_F(ReverseTunnelAcceptorExtensionTest, InitializeWithReporterConfig) {
  auto config = getConfigWithReporter();
  NiceMock<MockReporterFactory> reporter_factory;

  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();
    EXPECT_CALL(*reporter, onServerInitialized());
    return reporter;
  });

  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config);
  extension_->onServerInitialized(server_);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, InvalidReverseTunnelReporter) {
  auto config = getConfigWithReporter();
  NiceMock<MockReporterFactory> reporter_factory;

  EXPECT_THROW(ReverseTunnelAcceptorExtension(*socket_interface_, context_, config),
               EnvoyException);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, ValidateConnectionReporting) {
  auto config = getConfigWithReporter();

  std::string node_id = "node";
  std::string cluster_id = "cluster";
  std::string tenant_id = "tenant";

  NiceMock<MockReporterFactory> reporter_factory;

  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter())
      .Times(1)
      .WillOnce([&node_id, &cluster_id, &tenant_id]() {
        auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();

        EXPECT_CALL(*reporter,
                    reportConnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                          testing::Eq(tenant_id), testing::_, testing::Eq(200)));

        return reporter;
      });

  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config);
  extension_->reportConnection(node_id, cluster_id, tenant_id, 0, 200);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, ValidateDisconnectionReporting) {
  auto config = getConfigWithReporter();

  std::string node_id = "node";
  std::string cluster_id = "cluster";

  NiceMock<MockReporterFactory> reporter_factory;

  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&node_id, &cluster_id]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();

    EXPECT_CALL(*reporter, reportDisconnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                                    testing::Eq(123)));

    return reporter;
  });

  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config);
  extension_->reportDisconnection(node_id, cluster_id, 123);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, ValidateGoAwayReporting) {
  auto config = getConfigWithReporter();

  std::string node_id = "node";
  std::string cluster_id = "cluster";

  NiceMock<MockReporterFactory> reporter_factory;

  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&node_id, &cluster_id]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();

    EXPECT_CALL(*reporter,
                reportGoAwayEvent(testing::Eq(node_id), testing::Eq(cluster_id), testing::Eq(123)));

    return reporter;
  });

  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config);
  extension_->reportGoAway(node_id, cluster_id, 123);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, ReportGoAwayWithoutReporter) {
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  extension_->reportGoAway("node", "cluster", 123);
}

// Helper function to get aggregate metric values from stats store.
std::pair<uint64_t, uint64_t> getAggregateMetrics(Stats::Scope& stats_store,
                                                  const std::string& stat_prefix,
                                                  const std::string& dispatcher_name) {
  uint64_t total_clusters_value = 0;
  uint64_t total_nodes_value = 0;
  std::string expected_clusters_stat =
      fmt::format("{}.{}.total_clusters", stat_prefix, dispatcher_name);
  std::string expected_nodes_stat = fmt::format("{}.{}.total_nodes", stat_prefix, dispatcher_name);

  Stats::IterateFn<Stats::Gauge> gauge_callback =
      [&total_clusters_value, &total_nodes_value, &expected_clusters_stat,
       &expected_nodes_stat](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    if (gauge_name == expected_clusters_stat && gauge->used()) {
      total_clusters_value = gauge->value();
    }
    if (gauge_name == expected_nodes_stat && gauge->used()) {
      total_nodes_value = gauge->value();
    }
    return true;
  };
  stats_store.iterate(gauge_callback);
  return {total_clusters_value, total_nodes_value};
}

TEST_F(ReverseTunnelAcceptorExtensionTest, AggregateMetricsBasicIncrement) {
  setupThreadLocalSlot();

  // Initially, aggregate metrics should be 0.
  auto& stats_store = extension_->getStatsScope();
  auto [total_clusters, total_nodes] =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 0);
  EXPECT_EQ(total_nodes, 0);

  // Add connections to different clusters/nodes.
  extension_->updateConnectionStats("node1", "cluster1", true);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 1);
  EXPECT_EQ(total_nodes, 1);

  extension_->updateConnectionStats("node2", "cluster2", true);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 2);
  EXPECT_EQ(total_nodes, 2);

  extension_->updateConnectionStats("node3", "cluster3", true);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 3);
  EXPECT_EQ(total_nodes, 3);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, AggregateMetricsUniqueCounting) {
  setupThreadLocalSlot();

  auto& stats_store = extension_->getStatsScope();

  // Add multiple connections to the same cluster/node - should still count as 1 unique.
  extension_->updateConnectionStats("node1", "cluster1", true);
  extension_->updateConnectionStats("node1", "cluster1", true);
  extension_->updateConnectionStats("node1", "cluster1", true);

  auto [total_clusters, total_nodes] =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 1); // Only 1 unique cluster
  EXPECT_EQ(total_nodes, 1);    // Only 1 unique node

  // Add connections to different clusters/nodes.
  extension_->updateConnectionStats("node2", "cluster2", true);
  extension_->updateConnectionStats("node3", "cluster1", true); // Same cluster, different node

  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 2); // cluster1 and cluster2
  EXPECT_EQ(total_nodes, 3);    // node1, node2, node3
}

TEST_F(ReverseTunnelAcceptorExtensionTest, AggregateMetricsDecrement) {
  setupThreadLocalSlot();

  auto& stats_store = extension_->getStatsScope();

  // Add connections.
  extension_->updateConnectionStats("node1", "cluster1", true);
  extension_->updateConnectionStats("node1", "cluster1",
                                    true); // 2 connections to same cluster/node
  extension_->updateConnectionStats("node2", "cluster2", true);
  extension_->updateConnectionStats("node3", "cluster3", true);

  auto [total_clusters, total_nodes] =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 3);
  EXPECT_EQ(total_nodes, 3);

  // Decrement one connection from node1/cluster1 - should still be present (count > 0).
  extension_->updateConnectionStats("node1", "cluster1", false);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 3); // Still 3 unique clusters
  EXPECT_EQ(total_nodes, 3);    // Still 3 unique nodes

  // Decrement the last connection from node1/cluster1 - should be removed.
  extension_->updateConnectionStats("node1", "cluster1", false);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 2); // cluster1 removed
  EXPECT_EQ(total_nodes, 2);    // node1 removed

  // Decrement node2/cluster2 - should be removed.
  extension_->updateConnectionStats("node2", "cluster2", false);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 1); // Only cluster3 remains
  EXPECT_EQ(total_nodes, 1);    // Only node3 remains

  // Decrement node3/cluster3 - should be removed, back to 0.
  extension_->updateConnectionStats("node3", "cluster3", false);
  std::tie(total_clusters, total_nodes) =
      getAggregateMetrics(stats_store, "test_scope.reverse_connections", "worker_0");
  EXPECT_EQ(total_clusters, 0);
  EXPECT_EQ(total_nodes, 0);
}

// Test extension initialization with tenant isolation enabled.
TEST_F(ReverseTunnelAcceptorExtensionTest, ExtensionInitializationWithTenantIsolation) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface tenant_isolation_config;
  tenant_isolation_config.set_stat_prefix("reverse_connections");
  tenant_isolation_config.mutable_enable_tenant_isolation()->set_value(true);

  auto tenant_isolation_extension = std::make_unique<ReverseTunnelAcceptorExtension>(
      *socket_interface_, context_, tenant_isolation_config);

  EXPECT_TRUE(tenant_isolation_extension->enableTenantIsolation());
}

// Test extension initialization without tenant isolation (default behavior).
TEST_F(ReverseTunnelAcceptorExtensionTest, ExtensionInitializationWithoutTenantIsolation) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface default_config;
  default_config.set_stat_prefix("reverse_connections");
  // Don't set enable_tenant_isolation - should default to false.

  auto default_extension = std::make_unique<ReverseTunnelAcceptorExtension>(
      *socket_interface_, context_, default_config);

  EXPECT_FALSE(default_extension->enableTenantIsolation());
}

// Test tenant isolation flag is propagated to socket manager during TLS initialization.
TEST_F(ReverseTunnelAcceptorExtensionTest, ExtensionTenantIsolationPropagatedToSocketManager) {
  config_.mutable_enable_tenant_isolation()->set_value(true);
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);

  extension_->onWorkerThreadInitialized();

  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);
  auto* socket_manager = registry->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  EXPECT_TRUE(socket_manager->tenantIsolationEnabled());
}

// reachableTunnels() reconstructs the (tenant, cluster, node, count) tuples from the composite
// gauges, aggregated across workers.
TEST_F(ReverseTunnelAcceptorExtensionTest, ReachableTunnels) {
  setupThreadLocalSlot();

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node1", "cluster1", true, false);
  extension_->updateConnectionStats("node2", "cluster2", true, false);

  auto tunnels = extension_->reachableTunnels();
  ASSERT_EQ(2, tunnels.size());

  absl::flat_hash_map<std::string, ReverseTunnelAcceptorExtension::ReachableTunnel> by_node;
  for (const auto& tunnel : tunnels) {
    by_node[tunnel.node_id] = tunnel;
  }

  ASSERT_TRUE(by_node.contains("node1"));
  EXPECT_EQ("cluster1", by_node["node1"].cluster_id);
  EXPECT_EQ(2, by_node["node1"].connection_count);

  ASSERT_TRUE(by_node.contains("node2"));
  EXPECT_EQ("cluster2", by_node["node2"].cluster_id);
  EXPECT_EQ(1, by_node["node2"].connection_count);
}

// A tunnel whose connection count drops to zero is no longer reported.
TEST_F(ReverseTunnelAcceptorExtensionTest, ReachableTunnelsRemovedAtZero) {
  setupThreadLocalSlot();

  extension_->updateConnectionStats("node1", "cluster1", true, false);
  EXPECT_EQ(1, extension_->reachableTunnels().size());

  extension_->updateConnectionStats("node1", "cluster1", false, false);
  EXPECT_TRUE(extension_->reachableTunnels().empty());
}

// With tenant isolation, the reported node id is the tenant-scoped identifier (the host key).
TEST_F(ReverseTunnelAcceptorExtensionTest, ReachableTunnelsTenantScoped) {
  setupThreadLocalSlot();

  const std::string node_id =
      ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a", "node1");
  const std::string cluster_id =
      ReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a",
                                                                               "cluster1");
  extension_->updateConnectionStats(node_id, cluster_id, true, true);

  auto tunnels = extension_->reachableTunnels();
  ASSERT_EQ(1, tunnels.size());
  EXPECT_EQ("tenant-a:node1", tunnels[0].node_id);
  EXPECT_EQ("tenant-a:cluster1", tunnels[0].cluster_id);
  EXPECT_EQ(1, tunnels[0].connection_count);
}

// reachableTunnels() returns nothing when detailed stats are disabled (no composite gauges exist).
TEST_F(ReverseTunnelAcceptorExtensionTest, ReachableTunnelsEmptyWithoutDetailedStats) {
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface no_stats_config;
  no_stats_config.set_stat_prefix("reverse_connections");
  no_stats_config.set_enable_detailed_stats(false);
  auto no_stats_extension = std::make_unique<ReverseTunnelAcceptorExtension>(
      *socket_interface_, context_, no_stats_config);

  no_stats_extension->updateConnectionStats("node1", "cluster1", true, false);
  EXPECT_TRUE(no_stats_extension->reachableTunnels().empty());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, HistogramsCreatedInTLS) {
  setupThreadLocalSlot();

  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  EXPECT_NE(registry->cx_upgrade_time_, nullptr);
  EXPECT_NE(registry->cx_idle_expire_time_, nullptr);
  EXPECT_NE(registry->cx_post_upgrade_lifetime_, nullptr);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, UpdateUpgradeTimeRecordsCorrectValue) {
  setupThreadLocalSlot();

  NiceMock<Stats::MockHistogram> mock_histogram;
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);
  registry->cx_upgrade_time_ = &mock_histogram;

  MonotonicTime start(std::chrono::milliseconds(100));
  MonotonicTime end(std::chrono::milliseconds(200));

  EXPECT_CALL(mock_histogram, recordValue(100));
  extension_->updateUpgradeTime(start, end);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, UpdateIdleExpireTimeRecordsCorrectValue) {
  setupThreadLocalSlot();

  NiceMock<Stats::MockHistogram> mock_histogram;
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);
  registry->cx_idle_expire_time_ = &mock_histogram;

  MonotonicTime start(std::chrono::milliseconds(100));
  MonotonicTime end(std::chrono::milliseconds(350));

  EXPECT_CALL(mock_histogram, recordValue(250));
  extension_->updateIdleExpireTime(start, end);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, UpdateMethodsNoOpWithoutTLS) {
  MonotonicTime start(std::chrono::milliseconds(0));
  MonotonicTime end(std::chrono::milliseconds(100));

  extension_->updateUpgradeTime(start, end);
  extension_->updateIdleExpireTime(start, end);
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetThreadLocalSocketManagerReturnsNullWithoutTls) {
  EXPECT_EQ(nullptr, ReverseTunnelAcceptorExtension::getThreadLocalSocketManager());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetThreadLocalSocketManagerReturnsNullWithoutExtension) {
  saved_global_extension_ = globalAcceptor().extension_;
  globalAcceptor().extension_ = nullptr;
  EXPECT_EQ(nullptr, ReverseTunnelAcceptorExtension::getThreadLocalSocketManager());
  globalAcceptor().extension_ = saved_global_extension_;
}

TEST_F(ReverseTunnelAcceptorExtensionTest, GetThreadLocalSocketManagerReturnsManagerWhenWired) {
  saved_global_extension_ = globalAcceptor().extension_;
  globalAcceptor().extension_ = extension_.get();
  setupThreadLocalSlot();
  EXPECT_EQ(thread_local_registry_->socketManager(),
            ReverseTunnelAcceptorExtension::getThreadLocalSocketManager());
  globalAcceptor().extension_ = saved_global_extension_;
}

namespace {

constexpr absl::string_view kUpstreamSocketInterfaceName =
    "envoy.bootstrap.reverse_tunnel.upstream_socket_interface";

class NonSocketInterfaceFactory : public Server::Configuration::BootstrapExtensionFactory {
public:
  std::string name() const override { return std::string(kUpstreamSocketInterfaceName); }
  Server::BootstrapExtensionCreationResult
  createBootstrapExtension(const Protobuf::Message&,
                           Server::Configuration::ServerFactoryContext&) override {
    return nullptr;
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
};

class NonAcceptorSocketInterface : public Network::SocketInterfaceBase {
public:
  std::string name() const override { return std::string(kUpstreamSocketInterfaceName); }
  Network::IoHandlePtr socket(Network::Socket::Type, Network::Address::Type,
                              Network::Address::IpVersion, bool,
                              const Network::SocketCreationOptions&) const override {
    return nullptr;
  }
  Network::IoHandlePtr socket(Network::Socket::Type, const Network::Address::InstanceConstSharedPtr,
                              const Network::SocketCreationOptions&) const override {
    return nullptr;
  }
  bool ipFamilySupported(int) override { return false; }
  Server::BootstrapExtensionCreationResult
  createBootstrapExtension(const Protobuf::Message&,
                           Server::Configuration::ServerFactoryContext&) override {
    return nullptr;
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
};

} // namespace

TEST(GetThreadLocalSocketManager, ReturnsNullWhenInterfaceMissing) {
  NonSocketInterfaceFactory factory;
  Registry::InjectFactory<Server::Configuration::BootstrapExtensionFactory> inject(factory);
  EXPECT_EQ(nullptr, ReverseTunnelAcceptorExtension::getThreadLocalSocketManager());
}

TEST_F(ReverseTunnelAcceptorExtensionTest, UpdateConnectionStatsHonorsEmitDetailedStatsFalse) {
  setupThreadLocalSlot();

  // Normal cluster emits detailed per-node/per-cluster gauges.
  extension_->updateConnectionStats("cluster-node", "cluster-a", true, false, true);
  // Ephemeral node skips detailed gauges while still updating per-worker aggregate totals.
  extension_->updateConnectionStats("eph-node", "eph-node", true, false, false);

  auto find_gauge = [&](const std::string& suffix) -> Stats::GaugeOptConstRef {
    for (const auto& gauge : stats_store_.gauges()) {
      if (gauge->name().find(suffix) != std::string::npos) {
        return *gauge;
      }
    }
    return std::nullopt;
  };

  ASSERT_TRUE(find_gauge("reverse_connections.nodes.cluster-node").has_value());
  EXPECT_EQ(find_gauge("reverse_connections.nodes.cluster-node")->value(), 1);
  EXPECT_FALSE(find_gauge("eph-node").has_value());
  EXPECT_EQ(thread_local_registry_->total_nodes_gauge_->value(), 2);
  EXPECT_EQ(thread_local_registry_->total_clusters_gauge_->value(), 2);

  extension_->updateConnectionStats("eph-node", "eph-node", false, false, false);
  EXPECT_FALSE(find_gauge("eph-node").has_value());
  EXPECT_EQ(thread_local_registry_->total_nodes_gauge_->value(), 1);
  EXPECT_EQ(thread_local_registry_->total_clusters_gauge_->value(), 1);
}

TEST(GetThreadLocalSocketManager, ReturnsNullWhenFactoryIsNotAcceptor) {
  NonAcceptorSocketInterface factory;
  Registry::InjectFactory<Server::Configuration::BootstrapExtensionFactory> inject(factory);
  EXPECT_EQ(nullptr, ReverseTunnelAcceptorExtension::getThreadLocalSocketManager());
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
