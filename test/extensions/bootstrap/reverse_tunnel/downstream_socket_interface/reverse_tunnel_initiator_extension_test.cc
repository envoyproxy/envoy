#include <algorithm>
#include <memory>

#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/core/v3/protocol.pb.validate.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.validate.h"
#include "envoy/extensions/formatter/file_content/v3/file_content.pb.h"
#include "envoy/registry/registry.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/network/connection_socket_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/thread_local/thread_local_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/handshake_initiator.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_initiator.h"

#include "test/common/formatter/command_extension.h"
#include "test/mocks/access_log/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/admin_stream.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Contains;
using testing::HasSubstr;
using testing::IsSupersetOf;
using testing::Key;
using testing::NiceMock;
using testing::Pair;
using testing::Return;
using testing::ReturnRef;
using testing::SaveArg;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// Reads the formatted handshake headers the extension publishes.
class ReverseTunnelInitiatorExtensionPeer {
public:
  static HandshakeHeadersConstSharedPtr formattedHeaders(ReverseTunnelInitiatorExtension& ext) {
    return ext.handshake_headers_->headers;
  }
};

// Captures the handshake request an initiator handshake factory sends on a mock connection.
class HandshakeRequestCapture : public InitiatorHandshakeCallbacks {
public:
  HandshakeRequestCapture() {
    ON_CALL(connection_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));
    connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
        *Network::Utility::resolveUrl("tcp://10.0.0.5:9443"));
    ON_CALL(connection_, write(_, _)).WillByDefault([this](Buffer::Instance& data, bool) -> void {
      absl::StrAppend(&written_, data.toString());
      data.drain(data.length());
    });
    ON_CALL(*host_, cluster()).WillByDefault(ReturnRef(*cluster_info_));
  }

  // Starts one handshake from the factory and returns the request bytes it wrote.
  std::string send(const InitiatorHandshakeConfigurator& configurator) {
    written_.clear();
    auto handshake = configurator.createHandshake(*this);
    EXPECT_TRUE(handshake->start(std::nullopt).accepted);
    handshake->cancel();
    return written_;
  }

  // InitiatorHandshakeCallbacks
  Network::ClientConnection& connection() override { return connection_; }
  Upstream::HostDescriptionConstSharedPtr host() override { return host_; }
  const std::string& clusterName() override { return cluster_name_; }
  const std::string& srcTenantId() override { return tenant_id_; }
  const std::string& srcClusterId() override { return cluster_id_; }
  const std::string& srcNodeId() override { return node_id_; }
  void onHandshakeDone(HandshakeOutcome, std::optional<std::chrono::milliseconds>) override {}
  absl::string_view reverseConnectionId() const override { return "test-reverse-conn-id"; }

private:
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};
  NiceMock<Network::MockClientConnection> connection_;
  std::shared_ptr<NiceMock<Upstream::MockClusterInfo>> cluster_info_{
      std::make_shared<NiceMock<Upstream::MockClusterInfo>>()};
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> host_{
      std::make_shared<NiceMock<Upstream::MockHostDescription>>()};
  std::string cluster_name_{"remote-cluster"};
  std::string tenant_id_{"test-tenant"};
  std::string cluster_id_{"test-cluster"};
  std::string node_id_{"test-node"};
  std::string written_;
};

class ReverseTunnelInitiatorExtensionTest : public testing::Test {
protected:
  ReverseTunnelInitiatorExtensionTest() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));

    // Configure stat_prefix.
    config_.set_stat_prefix("reverse_connections");
    // Enable detailed stats for tests that need per-host/cluster stats.
    config_.set_enable_detailed_stats(true);

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelInitiator>();

    // Create the extension.
    extension_ = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);
  }

  // Helper function to set up thread local slot for tests.
  void setupThreadLocalSlot() {
    // Create a thread local registry.
    thread_local_registry_ =
        std::make_shared<DownstreamSocketThreadLocal>(dispatcher_, *stats_scope_);

    // Create the actual TypedSlot.
    tls_slot_ = ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);

    // Set up the slot to return our registry.
    tls_slot_->set([registry = thread_local_registry_](Event::Dispatcher&) { return registry; });

    // Set the slot in the extension using the test-only method.
    extension_->setTestOnlyTLSRegistry(std::move(tls_slot_));
  }

  void setupAnotherThreadLocalSlot() {
    // Create a thread local registry for the other dispatcher.
    another_thread_local_registry_ =
        std::make_shared<DownstreamSocketThreadLocal>(dispatcher_, *stats_scope_);

    // Create the actual TypedSlot.
    another_tls_slot_ =
        ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);

    // Set up the slot to return our registry.
    another_tls_slot_->set(
        [registry = another_thread_local_registry_](Event::Dispatcher&) { return registry; });

    // Set the slot in the extension using the test-only method.
    extension_->setTestOnlyTLSRegistry(std::move(another_tls_slot_));
  }

  // Helper to inject a mock access log into the extension (friend access).
  void addAccessLog(AccessLog::InstanceSharedPtr log) {
    extension_->access_logs_.push_back(std::move(log));
  }

  static os_fd_t createTestSocket() {
    const os_fd_t fd =
        Api::OsSysCallsSingleton::get().socket(AF_INET, SOCK_STREAM, 0).return_value_;
    EXPECT_TRUE(SOCKET_VALID(fd));
    return fd;
  }

  std::unique_ptr<ReverseConnectionIOHandle>
  createTestIOHandle(const ReverseConnectionSocketConfig& config) {
    return std::make_unique<ReverseConnectionIOHandle>(createTestSocket(), config, cluster_manager_,
                                                       *extension_, *stats_scope_);
  }

  // Mirrors ReverseConnectionIOHandle::accept(): the tunnel handle registers itself with the
  // worker registry on construction and unregisters on destruction.
  static std::unique_ptr<DownstreamReverseConnectionIOHandle>
  createTunnelHandle(ReverseConnectionIOHandle& parent, const std::string& key) {
    auto socket = std::make_unique<Network::ConnectionSocketImpl>(
        std::make_unique<Network::IoSocketHandleImpl>(createTestSocket()), nullptr, nullptr);
    return std::make_unique<DownstreamReverseConnectionIOHandle>(std::move(socket), &parent, key,
                                                                 /*connection_id=*/1);
  }

  void TearDown() override {
    tls_slot_.reset();
    thread_local_registry_.reset();
    extension_.reset();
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
  std::unique_ptr<ReverseTunnelInitiatorExtension> extension_;

  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> thread_local_registry_;
  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> another_tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> another_thread_local_registry_;
};

// Basic functionality tests.
TEST_F(ReverseTunnelInitiatorExtensionTest, InitializeWithDefaultConfig) {
  // Test with empty config (should initialize successfully).
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface empty_config;

  auto extension_with_default =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, empty_config);

  EXPECT_NE(extension_with_default, nullptr);
  EXPECT_EQ(extension_with_default->statPrefix(), "reverse_tunnel_initiator");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, InitializeWithCustomStatPrefix) {
  EXPECT_EQ(extension_->statPrefix(), "reverse_connections");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeRequestPathDefaults) {
  HandshakeRequestCapture capture;
  const std::string request = capture.send(*extension_->handshakeConfigurator());
  EXPECT_THAT(request, HasSubstr(absl::StrCat(
                           "GET ", ReverseConnectionUtility::DEFAULT_REVERSE_TUNNEL_REQUEST_PATH,
                           " HTTP/1.1\r\n")));
  EXPECT_THAT(request, testing::Not(HasSubstr("upgrade:")));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeRequestPathOverride) {
  auto custom_config = config_;
  custom_config.mutable_http_handshake()->set_request_path("/custom/handshake");
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  HandshakeRequestCapture capture;
  EXPECT_THAT(capture.send(*custom_extension->handshakeConfigurator()),
              HasSubstr("GET /custom/handshake HTTP/1.1\r\n"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeUsesHttpUpgrade) {
  auto custom_config = config_;
  custom_config.mutable_http_handshake()->set_use_http_upgrade(true);
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  HandshakeRequestCapture capture;
  const std::string request = capture.send(*custom_extension->handshakeConfigurator());
  EXPECT_THAT(request, HasSubstr("connection: upgrade\r\n"));
  EXPECT_THAT(request, HasSubstr("upgrade: reverse-tunnel\r\n"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, MaxReconnectBackoffDefaults) {
  // Unset max_reconnect_backoff falls back to the historical 30s ceiling.
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface empty_config;
  auto extension_with_default =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, empty_config);
  EXPECT_EQ(extension_with_default->maxReconnectBackoffMs(), 30000);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, MaxReconnectBackoffOverride) {
  auto custom_config = config_;
  custom_config.mutable_max_reconnect_backoff()->set_seconds(5);
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  EXPECT_EQ(custom_extension->maxReconnectBackoffMs(), 5000);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, MaintainIntervalDefaults) {
  // Unset maintain_interval falls back to the historical 10s re-check.
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface empty_config;
  auto extension_with_default =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, empty_config);
  EXPECT_EQ(extension_with_default->maintainIntervalMs(), 10000);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, MaintainIntervalOverride) {
  auto custom_config = config_;
  custom_config.mutable_maintain_interval()->set_seconds(5);
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  EXPECT_EQ(custom_extension->maintainIntervalMs(), 5000);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, TunnelSetupTimeHistogramName) {
  auto custom_extension = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);
  EXPECT_EQ(custom_extension->tunnel_setup_time_.name(),
            "test_scope.reverse_connections.tunnel_setup_time");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, AdditionalHeadersOverride) {
  auto custom_config = config_;
  auto* hdr1 = custom_config.mutable_http_handshake()->add_additional_headers();
  hdr1->mutable_header()->set_key("x-custom-auth");
  hdr1->mutable_header()->set_value("token123");
  hdr1->set_append_action(envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS_OR_ADD);
  auto* hdr2 = custom_config.mutable_http_handshake()->add_additional_headers();
  hdr2->mutable_header()->set_key("x-request-id");
  hdr2->mutable_header()->set_value("abc-def");
  // hdr2 defaults to APPEND_IF_EXISTS_OR_ADD (proto default = 0).
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  HandshakeRequestCapture capture;
  const std::string request = capture.send(*custom_extension->handshakeConfigurator());
  EXPECT_THAT(request, HasSubstr("x-custom-auth: token123\r\n"));
  EXPECT_THAT(request, HasSubstr("x-request-id: abc-def\r\n"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeHeaderFormatters) {
  Envoy::Formatter::TestCommandFactory factory;
  Registry::InjectFactory<Envoy::Formatter::CommandParserFactory> register_factory(factory);

  auto custom_config = config_;
  auto* hdr = custom_config.mutable_http_handshake()->add_additional_headers();
  hdr->mutable_header()->set_key("authorization");
  hdr->mutable_header()->set_value("Bearer %COMMAND_EXTENSION()%");
  auto* formatter = custom_config.mutable_http_handshake()->add_formatters();
  formatter->set_name("envoy.formatter.TestFormatter");
  std::ignore = formatter->mutable_typed_config()->PackFrom(Protobuf::StringValue());

  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  // The handshake formatters are built in onServerInitialized(); until then the literal is sent.
  HandshakeRequestCapture capture;
  EXPECT_THAT(capture.send(*custom_extension->handshakeConfigurator()),
              HasSubstr("authorization: Bearer %COMMAND_EXTENSION()%\r\n"));
  custom_extension->onServerInitialized(server_);
  EXPECT_THAT(capture.send(*custom_extension->handshakeConfigurator()),
              HasSubstr("authorization: Bearer TestFormatter\r\n"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeUnknownFormatterThrows) {
  auto custom_config = config_;
  auto* formatter = custom_config.mutable_http_handshake()->add_formatters();
  formatter->set_name("envoy.formatter.does_not_exist");
  std::ignore = formatter->mutable_typed_config()->PackFrom(Protobuf::StringValue());

  // Construction succeeds; the formatters are resolved (and validated) in onServerInitialized().
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  EXPECT_THROW_WITH_REGEX(custom_extension->onServerInitialized(server_), EnvoyException,
                          "does_not_exist");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeHeadersLiteralWithoutFormatters) {
  auto custom_config = config_;
  auto* hdr = custom_config.mutable_http_handshake()->add_additional_headers();
  hdr->mutable_header()->set_key("x-literal");
  hdr->mutable_header()->set_value("100% literal");

  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  custom_extension->onServerInitialized(server_);
  HandshakeRequestCapture capture;
  EXPECT_THAT(capture.send(*custom_extension->handshakeConfigurator()),
              HasSubstr("x-literal: 100% literal\r\n"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, OnServerInitialized) {
  extension_->onServerInitialized(server_);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ParentStopAcceptingRequestedForwardsToHotRestart) {
  extension_->onServerInitialized(server_);
  // Once the server is captured, the query is forwarded to the hot restart implementation.
  EXPECT_CALL(server_.hot_restart_, parentStopAcceptingRequested())
      .WillOnce(Return(false))
      .WillOnce(Return(true));
  EXPECT_FALSE(extension_->parentStopAcceptingRequested());
  EXPECT_TRUE(extension_->parentStopAcceptingRequested());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ParentStopAcceptingRequestedTrueWithoutServer) {
  // Before onServerInitialized(), there is no server to reach hotRestart(); nothing to wait for.
  EXPECT_TRUE(extension_->parentStopAcceptingRequested());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, OnWorkerThreadInitialized) {
  // Test that onWorkerThreadInitialized creates thread local slot.
  extension_->onWorkerThreadInitialized();

  // Verify that the thread local slot was created by checking getLocalRegistry.
  EXPECT_NE(extension_->getLocalRegistry(), nullptr);
}

// Thread local registry access tests.
TEST_F(ReverseTunnelInitiatorExtensionTest, GetLocalRegistryBeforeInitialization) {
  // Before tls_slot_ is set, getLocalRegistry should return nullptr.
  EXPECT_EQ(extension_->getLocalRegistry(), nullptr);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, GetLocalRegistryAfterInitialization) {

  // First test with uninitialized TLS.
  EXPECT_EQ(extension_->getLocalRegistry(), nullptr);

  // Initialize the thread local slot.
  setupThreadLocalSlot();

  // Now getLocalRegistry should return the actual registry.
  auto* registry = extension_->getLocalRegistry();
  EXPECT_NE(registry, nullptr);
  EXPECT_EQ(registry, thread_local_registry_.get());

  // Test multiple calls return same registry.
  auto* registry2 = extension_->getLocalRegistry();
  EXPECT_EQ(registry, registry2);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, GetStatsScope) {
  // Test that getStatsScope returns the correct scope.
  EXPECT_EQ(&extension_->getStatsScope(), stats_scope_.get());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, DownstreamSocketThreadLocalScope) {
  // Set up thread local slot first.
  setupThreadLocalSlot();

  // Get the thread local registry.
  auto* registry = extension_->getLocalRegistry();
  EXPECT_NE(registry, nullptr);

  // Test that the scope() method returns the correct scope.
  EXPECT_EQ(&registry->scope(), stats_scope_.get());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, UpdateConnectionStatsIncrement) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Test updateConnectionStats with increment=true.
  std::string node_id = "test-node-123";
  std::string cluster_id = "test-cluster-456";
  std::string state_suffix = "connecting";

  // Call updateConnectionStats to increment.
  extension_->updateConnectionStats(node_id, cluster_id, state_suffix, true);

  // Verify that the correct stats were created and incremented using cross-worker stat map.
  auto stat_map = extension_->getCrossWorkerStatMap();

  std::string expected_node_stat =
      fmt::format("test_scope.reverse_connections.host.{}.{}", node_id, state_suffix);
  std::string expected_cluster_stat =
      fmt::format("test_scope.reverse_connections.cluster.{}.{}", cluster_id, state_suffix);

  EXPECT_EQ(stat_map[expected_node_stat], 1);
  EXPECT_EQ(stat_map[expected_cluster_stat], 1);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, UpdateConnectionStatsDecrement) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Test updateConnectionStats with increment=false.
  std::string node_id = "test-node-789";
  std::string cluster_id = "test-cluster-012";
  std::string state_suffix = "connected";

  // First increment to have something to decrement.
  extension_->updateConnectionStats(node_id, cluster_id, state_suffix, true);
  extension_->updateConnectionStats(node_id, cluster_id, state_suffix, true);

  // Verify incremented values using cross-worker stat map.
  auto stat_map = extension_->getCrossWorkerStatMap();
  std::string expected_node_stat =
      fmt::format("test_scope.reverse_connections.host.{}.{}", node_id, state_suffix);
  std::string expected_cluster_stat =
      fmt::format("test_scope.reverse_connections.cluster.{}.{}", cluster_id, state_suffix);

  EXPECT_EQ(stat_map[expected_node_stat], 2);
  EXPECT_EQ(stat_map[expected_cluster_stat], 2);

  // Now decrement.
  extension_->updateConnectionStats(node_id, cluster_id, state_suffix, false);

  // Get updated stats after decrement.
  stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map[expected_node_stat], 1);
  EXPECT_EQ(stat_map[expected_cluster_stat], 1);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, UpdateConnectionStatsMultipleStates) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Test updateConnectionStats with multiple different states.
  std::string node_id = "test-node-multi";
  std::string cluster_id = "test-cluster-multi";

  // Create stats for different states.
  extension_->updateConnectionStats(node_id, cluster_id, "connecting", true);
  extension_->updateConnectionStats(node_id, cluster_id, "connected", true);
  extension_->updateConnectionStats(node_id, cluster_id, "failed", true);

  // Verify all states have separate gauges using cross-worker stat map.
  auto stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map[fmt::format("test_scope.reverse_connections.host.{}.connecting", node_id)], 1);
  EXPECT_EQ(stat_map[fmt::format("test_scope.reverse_connections.host.{}.connected", node_id)], 1);
  EXPECT_EQ(stat_map[fmt::format("test_scope.reverse_connections.host.{}.failed", node_id)], 1);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, UpdateConnectionStatsEmptyValues) {
  // Test updateConnectionStats with empty values - should not update stats.
  auto& stats_store = extension_->getStatsScope();

  // Empty host_id - should not create/update stats.
  extension_->updateConnectionStats("", "test-cluster", "connecting", true);
  auto& empty_host_gauge = stats_store.gaugeFromString("reverse_connections.host..connecting",
                                                       Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(empty_host_gauge.value(), 0);

  // Empty cluster_id - should not create/update stats.
  extension_->updateConnectionStats("test-host", "", "connecting", true);
  auto& empty_cluster_gauge = stats_store.gaugeFromString("reverse_connections.cluster..connecting",
                                                          Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(empty_cluster_gauge.value(), 0);

  // Empty state_suffix - should not create/update stats.
  extension_->updateConnectionStats("test-host", "test-cluster", "", true);
  auto& empty_state_gauge = stats_store.gaugeFromString("reverse_connections.host.test-host.",
                                                        Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(empty_state_gauge.value(), 0);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, UpdateConnectionStatsWithDetailedStatsDisabled) {
  // Create an extension with detailed stats disabled.
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface no_stats_config;
  no_stats_config.set_stat_prefix("reverse_connections");
  no_stats_config.set_enable_detailed_stats(false);

  auto no_stats_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, no_stats_config);

  // Update connection stats - should not create any stats.
  no_stats_extension->updateConnectionStats("host1", "cluster1", "connecting", true);
  no_stats_extension->updateConnectionStats("host2", "cluster2", "connected", true);
  no_stats_extension->updateConnectionStats("host3", "cluster3", "failed", true);

  // Verify no stats were created by checking cross-worker stat map.
  auto cross_worker_stat_map = no_stats_extension->getCrossWorkerStatMap();
  EXPECT_TRUE(cross_worker_stat_map.empty());

  // Verify no per-worker stats were created by checking per-worker stat map.
  auto per_worker_stat_map = no_stats_extension->getPerWorkerStatMap();
  EXPECT_TRUE(per_worker_stat_map.empty());

  // Verify that the stats store doesn't have any gauges with our stat prefix.
  auto& stats_store = no_stats_extension->getStatsScope();
  bool found_detailed_stats = false;
  Stats::IterateFn<Stats::Gauge> gauge_callback =
      [&found_detailed_stats](const Stats::RefcountPtr<Stats::Gauge>& gauge) -> bool {
    const std::string& gauge_name = gauge->name();
    // Check if any detailed stats were created (host. or cluster. or worker_).
    if ((gauge_name.find(".host.") != std::string::npos ||
         gauge_name.find(".cluster.") != std::string::npos ||
         gauge_name.find(".worker_") != std::string::npos) &&
        gauge->used()) {
      found_detailed_stats = true;
      return false; // Stop iteration
    }
    return true;
  };
  stats_store.iterate(gauge_callback);
  EXPECT_FALSE(found_detailed_stats);
}

// incrementHandshakeStats should no-op when detailed stats are disabled.
TEST_F(ReverseTunnelInitiatorExtensionTest, IncrementHandshakeStatsWithDetailedStatsDisabled) {
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface no_stats_config;
  no_stats_config.set_stat_prefix("reverse_connections");
  no_stats_config.set_enable_detailed_stats(false);

  auto no_stats_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, no_stats_config);

  no_stats_extension->incrementHandshakeStats("cluster1", true, "");
  no_stats_extension->incrementHandshakeStats("cluster2", false, "timeout");

  auto cross_worker_stat_map = no_stats_extension->getCrossWorkerStatMap();
  EXPECT_TRUE(cross_worker_stat_map.empty());
}

// Test per-worker stats aggregation for one thread only (test thread)
TEST_F(ReverseTunnelInitiatorExtensionTest, GetPerWorkerStatMapSingleThread) {
  // Set up thread local slot first.
  setupThreadLocalSlot();

  // Update per-worker stats for the current (test) thread.
  extension_->updateConnectionStats("host1", "cluster1", "connecting", true);
  extension_->updateConnectionStats("host2", "cluster2", "connected", true);
  extension_->updateConnectionStats("host2", "cluster2", "connected", true);

  // Get the per-worker stat map.
  auto stat_map = extension_->getPerWorkerStatMap();

  // Verify the stats are collected correctly for worker_0.
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.host.host1.connecting"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.host.host2.connected"], 2);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1.connecting"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.worker_0.cluster.cluster2.connected"], 2);

  // Verify that only worker_0 stats are included.
  for (const auto& [stat_name, value] : stat_map) {
    EXPECT_THAT(stat_name, HasSubstr("worker_0"));
  }
}

// Test cross-thread stat map functions using multiple dispatchers.
TEST_F(ReverseTunnelInitiatorExtensionTest, GetCrossWorkerStatMapMultiThread) {
  // Set up thread local slot for the test thread (dispatcher name: "worker_0")
  setupThreadLocalSlot();

  // Set up another thread local slot for a different dispatcher (dispatcher name: "worker_1")
  setupAnotherThreadLocalSlot();

  // Simulate stats updates from worker_0.
  extension_->updateConnectionStats("host1", "cluster1", "connecting", true);
  extension_->updateConnectionStats("host1", "cluster1", "connecting", true); // Increment twice
  extension_->updateConnectionStats("host2", "cluster2", "connected", true);

  // Temporarily switch the thread local registry to simulate updates from worker_1.
  auto original_registry = thread_local_registry_;
  thread_local_registry_ = another_thread_local_registry_;

  // Update stats from worker_1.
  extension_->updateConnectionStats("host1", "cluster1", "connecting",
                                    true);                                // Increment from worker_1
  extension_->updateConnectionStats("host3", "cluster3", "failed", true); // New host from worker_1

  // Restore the original registry.
  thread_local_registry_ = original_registry;

  // Get the cross-worker stat map.
  auto stat_map = extension_->getCrossWorkerStatMap();

  // Verify that cross-worker stats are collected correctly across multiple dispatchers.
  // host1: incremented 3 times total (2 from worker_0 + 1 from worker_1)
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host1.connecting"], 3);
  // host2: incremented 1 time from worker_0
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host2.connected"], 1);
  // host3: incremented 1 time from worker_1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host3.failed"], 1);

  // cluster1: incremented 3 times total (2 from worker_0 + 1 from worker_1)
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster1.connecting"], 3);
  // cluster2: incremented 1 time from worker_0
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster2.connected"], 1);
  // cluster3: incremented 1 time from worker_1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster3.failed"], 1);

  // Test StatNameManagedStorage behavior: verify that calling updateConnectionStats again.
  // with the same names increments the existing gauges (not creates new ones)
  extension_->updateConnectionStats("host1", "cluster1", "connecting", true); // Increment again
  extension_->updateConnectionStats("host2", "cluster2", "connected", false); // Decrement to 0

  // Get stats again to verify the same gauges were updated.
  stat_map = extension_->getCrossWorkerStatMap();

  // Verify the gauge values were updated correctly (StatNameManagedStorage ensures same gauge)
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host1.connecting"], 4);       // 3 + 1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster1.connecting"], 4); // 3 + 1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host2.connected"], 0);        // 1 - 1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster2.connected"], 0);  // 1 - 1
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.host3.failed"], 1);           // unchanged
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.cluster3.failed"], 1);     // unchanged

  // Test per-worker decrement operations to cover the per-worker decrement code paths.
  // First, test decrements from worker_0 context.
  extension_->updateConnectionStats("host1", "cluster1", "connecting",
                                    false); // Decrement from worker_0

  // Get per-worker stats to verify decrements worked correctly for worker_0.
  auto per_worker_stat_map = extension_->getPerWorkerStatMap();

  // Verify worker_0 stats were decremented correctly.
  EXPECT_EQ(per_worker_stat_map["test_scope.reverse_connections.worker_0.host.host1.connecting"],
            3); // 4 - 1
  EXPECT_EQ(
      per_worker_stat_map["test_scope.reverse_connections.worker_0.cluster.cluster1.connecting"],
      3); // 4 - 1

  // Now test decrements from worker_1 context.
  thread_local_registry_ = another_thread_local_registry_;

  // Decrement some stats from worker_1.
  extension_->updateConnectionStats("host1", "cluster1", "connecting",
                                    false); // Decrement from worker_1
  extension_->updateConnectionStats("host3", "cluster3", "failed",
                                    false); // Decrement host3 to 0

  // Get per-worker stats from worker_1 context.
  auto worker1_stat_map = extension_->getPerWorkerStatMap();

  // Verify worker_1 stats were decremented correctly.
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.host.host1.connecting"],
            0); // 1 - 1
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.cluster.cluster1.connecting"],
            0); // 1 - 1
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.host.host3.failed"],
            0); // 1 - 1
  EXPECT_EQ(worker1_stat_map["test_scope.reverse_connections.worker_1.cluster.cluster3.failed"],
            0); // 1 - 1

  // Restore original registry.
  thread_local_registry_ = original_registry;
}

// Test getConnectionStatsSync using multiple dispatchers.
TEST_F(ReverseTunnelInitiatorExtensionTest, GetConnectionStatsSyncMultiThread) {
  // Set up thread local slot for the test thread (dispatcher name: "worker_0")
  setupThreadLocalSlot();

  // Set up another thread local slot for a different dispatcher (dispatcher name: "worker_1")
  setupAnotherThreadLocalSlot();

  // Simulate stats updates from worker_0.
  extension_->updateConnectionStats("host1", "cluster1", "connected", true);
  extension_->updateConnectionStats("host1", "cluster1", "connected", true); // Increment twice
  extension_->updateConnectionStats("host2", "cluster2", "connected", true);

  // Simulate stats updates from worker_1.
  // Temporarily switch the thread local registry to simulate the other dispatcher.
  auto original_registry = thread_local_registry_;
  thread_local_registry_ = another_thread_local_registry_;

  // Update stats from worker_1.
  extension_->updateConnectionStats("host1", "cluster1", "connected",
                                    true); // Increment from worker_1
  extension_->updateConnectionStats("host3", "cluster3", "connected",
                                    true); // New host from worker_1

  // Restore the original registry.
  thread_local_registry_ = original_registry;

  // Get connection stats synchronously.
  auto result = extension_->getConnectionStatsSync(std::chrono::milliseconds(100));
  auto& [connected_nodes, accepted_connections] = result;

  // Verify the result contains the expected data.
  EXPECT_FALSE(connected_nodes.empty() || accepted_connections.empty());

  // Verify that we have the expected host and cluster data.
  // host1: should be present (incremented 3 times total)
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host1") !=
              connected_nodes.end());
  // host2: should be present (incremented 1 time)
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host2") !=
              connected_nodes.end());
  // host3: should be present (incremented 1 time)
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host3") !=
              connected_nodes.end());

  // cluster1: should be present (incremented 3 times total)
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster1") !=
              accepted_connections.end());
  // cluster2: should be present (incremented 1 time)
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster2") !=
              accepted_connections.end());
  // cluster3: should be present (incremented 1 time)
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster3") !=
              accepted_connections.end());

  // Test StatNameManagedStorage behavior: verify that calling updateConnectionStats again.
  // with the same names updates the existing gauges and the sync result reflects this
  extension_->updateConnectionStats("host1", "cluster1", "connected", true);  // Increment again
  extension_->updateConnectionStats("host2", "cluster2", "connected", false); // Decrement to 0

  // Get connection stats again to verify the updated values.
  result = extension_->getConnectionStatsSync(std::chrono::milliseconds(100));
  auto& [updated_connected_nodes, updated_accepted_connections] = result;

  // Verify that host2 is no longer present (gauge value is 0)
  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "host2") ==
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster2") == updated_accepted_connections.end());

  // Verify that host1 and host3 are still present.
  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "host1") !=
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_connected_nodes.begin(), updated_connected_nodes.end(), "host3") !=
              updated_connected_nodes.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster1") != updated_accepted_connections.end());
  EXPECT_TRUE(std::find(updated_accepted_connections.begin(), updated_accepted_connections.end(),
                        "cluster3") != updated_accepted_connections.end());
}

// Test getConnectionStatsSync with timeouts.
TEST_F(ReverseTunnelInitiatorExtensionTest, GetConnectionStatsSyncTimeout) {
  // Test with a very short timeout to verify timeout behavior.
  auto result = extension_->getConnectionStatsSync(std::chrono::milliseconds(1));

  // With no connections and short timeout, should return empty results.
  auto& [connected_nodes, accepted_connections] = result;
  EXPECT_TRUE(connected_nodes.empty());
  EXPECT_TRUE(accepted_connections.empty());
}

// Test getConnectionStatsSync filters only "connected" state.
TEST_F(ReverseTunnelInitiatorExtensionTest, GetConnectionStatsSyncFiltersConnectedState) {
  // Set up thread local slot.
  setupThreadLocalSlot();

  // Add connections with different states.
  extension_->updateConnectionStats("host1", "cluster1", "connecting", true);
  extension_->updateConnectionStats("host2", "cluster2", "connected", true);
  extension_->updateConnectionStats("host3", "cluster3", "failed", true);
  extension_->updateConnectionStats("host4", "cluster4", "connected", true);

  // Get connection stats synchronously.
  auto result = extension_->getConnectionStatsSync(std::chrono::milliseconds(100));
  auto& [connected_nodes, accepted_connections] = result;

  // Should only include hosts/clusters with "connected" state.
  EXPECT_EQ(connected_nodes.size(), 2);
  EXPECT_EQ(accepted_connections.size(), 2);

  // Verify only connected hosts are included.
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host2") !=
              connected_nodes.end());
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host4") !=
              connected_nodes.end());

  // Verify connecting and failed hosts are NOT included.
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host1") ==
              connected_nodes.end());
  EXPECT_TRUE(std::find(connected_nodes.begin(), connected_nodes.end(), "host3") ==
              connected_nodes.end());

  // Verify only connected clusters are included.
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster2") !=
              accepted_connections.end());
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster4") !=
              accepted_connections.end());

  // Verify connecting and failed clusters are NOT included.
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster1") ==
              accepted_connections.end());
  EXPECT_TRUE(std::find(accepted_connections.begin(), accepted_connections.end(), "cluster3") ==
              accepted_connections.end());
}

// Configuration validation tests.
class ConfigValidationTest : public testing::Test {
protected:
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;

  ConfigValidationTest() {
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));
  }
};

TEST_F(ConfigValidationTest, ValidConfiguration) {
  // Test that valid configuration gets accepted.
  ReverseTunnelInitiator initiator;

  // Should succeed when creating bootstrap extension.
  ASSERT_OK(initiator.createBootstrapExtension(config_, context_));
}

TEST_F(ConfigValidationTest, EmptyConfiguration) {
  // Test that empty configuration still works.
  ReverseTunnelInitiator initiator;

  // Should succeed with empty config.
  ASSERT_OK(initiator.createBootstrapExtension(config_, context_));
}

TEST_F(ConfigValidationTest, EmptyStatPrefix) {
  // Test that empty stat_prefix still works with default.
  ReverseTunnelInitiator initiator;

  // Should succeed and should use default prefix.
  ASSERT_OK(initiator.createBootstrapExtension(config_, context_));
}

// Access log tests.
TEST_F(ReverseTunnelInitiatorExtensionTest, AccessLogsEmptyByDefault) {
  // Default config has no access_log entries.
  EXPECT_TRUE(extension_->accessLogs().empty());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogNoOpsWhenEmpty) {
  // emitAccessLog should be a no-op when no access logs are configured.
  Event::SimulatedTimeSystem time_system;
  extension_->emitAccessLog(time_system, "handshake_success", "node1", "cluster1", "tenant1",
                            "upstream_cluster", "10.0.0.1:443", "conn-key-1", "worker_0", "42", "");
  // No crash, no side effects — just verifying the early return.
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogCallsLoggers) {
  // Inject a mock access log.
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  // Expect log() to be called once.
  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        // Verify metadata was populated correctly.
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_THAT(
            metadata.fields(),
            UnorderedElementsAre(
                IsStructString("event", "handshake_success"), IsStructString("node_id", "node1"),
                IsStructString("cluster_id", "cluster1"), IsStructString("tenant_id", "tenant1"),
                IsStructString("upstream_cluster", "my_upstream"),
                IsStructString("host_address", "10.0.0.1:443"),
                IsStructString("connection_key", "conn-123"),
                IsStructString("worker_id", "worker_1"), IsStructString("connection_id", "555"),
                IsStructString("error", "")));
      });

  extension_->emitAccessLog(time_system, "handshake_success", "node1", "cluster1", "tenant1",
                            "my_upstream", "10.0.0.1:443", "conn-123", "worker_1", "555", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogWithError) {
  // Inject a mock access log.
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  // Expect log() to be called with error metadata.
  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(IsStructString("event", "handshake_failure"),
                                                IsStructString("error", "connection refused"))));
      });

  extension_->emitAccessLog(time_system, "handshake_failure", "node1", "cluster1", "tenant1",
                            "my_upstream", "10.0.0.1:443", "conn-456", "worker_1", "456",
                            "connection refused");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogMultipleLoggers) {
  // Inject two mock access logs.
  auto mock_log1 = std::make_shared<AccessLog::MockInstance>();
  auto mock_log2 = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log1);
  addAccessLog(mock_log2);

  Event::SimulatedTimeSystem time_system;

  // Both loggers should be called.
  EXPECT_CALL(*mock_log1, log(_, _));
  EXPECT_CALL(*mock_log2, log(_, _));

  extension_->emitAccessLog(time_system, "connection_closed", "node1", "cluster1", "tenant1",
                            "my_upstream", "10.0.0.1:443", "conn-789", "worker_1", "789", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogConnectionClosedFullMetadata) {
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_THAT(metadata.fields(),
                    UnorderedElementsAre(IsStructString("event", "connection_closed"),
                                         IsStructString("node_id", "node-abc"),
                                         IsStructString("cluster_id", "cluster-xyz"),
                                         IsStructString("tenant_id", "tenant-123"),
                                         IsStructString("upstream_cluster", "us-west-cluster"),
                                         IsStructString("host_address", "192.168.1.100:8443"),
                                         IsStructString("connection_key", "conn-close-001"),
                                         IsStructString("worker_id", "worker_3"),
                                         IsStructString("connection_id", "1001"),
                                         IsStructString("error", "")));
      });

  extension_->emitAccessLog(time_system, "connection_closed", "node-abc", "cluster-xyz",
                            "tenant-123", "us-west-cluster", "192.168.1.100:8443", "conn-close-001",
                            "worker_3", "1001", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogWithEmptyOptionalFields) {
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_THAT(
            metadata.fields(),
            UnorderedElementsAre(IsStructString("event", "handshake_success"),
                                 IsStructString("tenant_id", ""), IsStructString("worker_id", ""),
                                 IsStructString("connection_id", ""), IsStructString("error", ""),
                                 IsStructString("node_id", "node1"),
                                 IsStructString("cluster_id", "cluster1"),
                                 IsStructString("upstream_cluster", "my_upstream"),
                                 IsStructString("host_address", "10.0.0.1:443"),
                                 IsStructString("connection_key", "conn-empty")));
      });

  extension_->emitAccessLog(time_system, "handshake_success", "node1", "cluster1", "",
                            "my_upstream", "10.0.0.1:443", "conn-empty", "", "", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogVerifiesMetadataNamespace) {
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& filter_metadata = stream_info.dynamicMetadata().filter_metadata();
        EXPECT_THAT(filter_metadata, UnorderedElementsAre(Key("envoy.reverse_tunnel.initiator")));
      });

  extension_->emitAccessLog(time_system, "handshake_success", "n", "c", "t", "u", "h", "k", "w",
                            "1", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, EmitAccessLogErrorFieldAlwaysPresent) {
  auto mock_log = std::make_shared<AccessLog::MockInstance>();
  addAccessLog(mock_log);

  Event::SimulatedTimeSystem time_system;

  EXPECT_CALL(*mock_log, log(_, _))
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_THAT(metadata.fields(), Contains(IsStructString("error", "")));
      });

  extension_->emitAccessLog(time_system, "handshake_success", "node1", "cluster1", "tenant1",
                            "upstream", "10.0.0.1:443", "conn-1", "worker_0", "1", "");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, IndexParsesWorkerDispatcherName) {
  Stats::IsolatedStoreImpl store;
  auto scope = store.createScope("idx.");
  NiceMock<Event::MockDispatcher> worker0{"worker_0"};
  NiceMock<Event::MockDispatcher> worker1{"worker_1"};
  NiceMock<Event::MockDispatcher> worker42{"worker_42"};
  NiceMock<Event::MockDispatcher> main{"main_thread"};
  NiceMock<Event::MockDispatcher> non_numeric{"worker_abc"};
  NiceMock<Event::MockDispatcher> empty_suffix{"worker_"};
  NiceMock<Event::MockDispatcher> not_prefixed{"notworker_0"};

  auto expect_index = [](std::optional<size_t> got, size_t want) {
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(*got, want);
  };

  expect_index(DownstreamSocketThreadLocal(worker0, *scope).index(), 0);
  expect_index(DownstreamSocketThreadLocal(worker1, *scope).index(), 1);
  expect_index(DownstreamSocketThreadLocal(worker42, *scope).index(), 42);

  EXPECT_EQ(DownstreamSocketThreadLocal(main, *scope).index(), std::nullopt);
  EXPECT_EQ(DownstreamSocketThreadLocal(non_numeric, *scope).index(), std::nullopt);
  EXPECT_EQ(DownstreamSocketThreadLocal(empty_suffix, *scope).index(), std::nullopt);
  EXPECT_EQ(DownstreamSocketThreadLocal(not_prefixed, *scope).index(), std::nullopt);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ActiveTunnelsCountsTunnelHandles) {
  setupThreadLocalSlot();
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  ReverseConnectionSocketConfig config_a;
  config_a.src_cluster_id = "cluster-a";
  config_a.src_node_id = "node-a";
  auto parent_a = createTestIOHandle(config_a);

  ReverseConnectionSocketConfig config_b;
  config_b.src_cluster_id = "cluster-b";
  config_b.src_node_id = "node-b";
  config_b.src_tenant_id = "tenant-b";
  auto parent_b = createTestIOHandle(config_b);

  // A listener handle with no accepted tunnels is not reported.
  absl::flat_hash_map<std::string, size_t> empty;
  registry->activeTunnels(empty);
  EXPECT_TRUE(empty.empty());

  auto tunnel_a1 = createTunnelHandle(*parent_a, "a1");
  auto tunnel_a2 = createTunnelHandle(*parent_a, "a2");
  auto tunnel_b1 = createTunnelHandle(*parent_b, "b1");

  absl::flat_hash_map<std::string, size_t> map;
  registry->activeTunnels(map);
  EXPECT_THAT(map, UnorderedElementsAre(Pair("node-a:cluster-a:", 2),
                                        Pair("node-b:cluster-b:tenant-b", 1)));

  tunnel_a1.reset();
  tunnel_b1.reset();
  absl::flat_hash_map<std::string, size_t> after_close;
  registry->activeTunnels(after_close);
  EXPECT_THAT(after_close, UnorderedElementsAre(Pair("node-a:cluster-a:", 1)));
}

// Stopping the listener resets its file events, but accepted tunnels stay open and must still be
// reported until they close.
TEST_F(ReverseTunnelInitiatorExtensionTest, ActiveTunnelsSurviveListenerResetFileEvents) {
  setupThreadLocalSlot();
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-a";
  config.src_node_id = "node-a";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "a1");

  parent->resetFileEvents();

  absl::flat_hash_map<std::string, size_t> map;
  registry->activeTunnels(map);
  EXPECT_THAT(map, UnorderedElementsAre(Pair("node-a:cluster-a:", 1)));

  tunnel.reset();
  absl::flat_hash_map<std::string, size_t> after_close;
  registry->activeTunnels(after_close);
  EXPECT_TRUE(after_close.empty());
}

// Parent listener teardown detaches live child tunnels; activeTunnels must still report the
// draining tunnel safely without dereferencing the null parent, and destroying the child must
// unregister it from the worker registry so no dangling pointer remains.
TEST_F(ReverseTunnelInitiatorExtensionTest,
       ActiveTunnelsSurviveParentTeardownAndUnregisterOnChildClose) {
  setupThreadLocalSlot();
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-a";
  config.src_node_id = "node-a";
  config.src_tenant_id = "tenant-a";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "a1");

  // Destroy parent first (triggers detachParent() on live child).
  parent.reset();
  EXPECT_TRUE(tunnel->listenerStopped());

  // Inspecting active tunnels while the detached child is alive must not dereference null parent.
  absl::flat_hash_map<std::string, size_t> while_draining;
  registry->activeTunnels(while_draining);
  EXPECT_THAT(while_draining, UnorderedElementsAre(Pair("node-a:cluster-a:tenant-a", 1)));

  // Closing and destroying the detached child must still unregister it from io_handles_.
  tunnel.reset();
  absl::flat_hash_map<std::string, size_t> after_close;
  registry->activeTunnels(after_close);
  EXPECT_TRUE(after_close.empty());
}

// Regression test isolating the destructor unregistration path after parent teardown.
TEST_F(ReverseTunnelInitiatorExtensionTest,
       ActiveTunnelsUnregistersChildAfterParentTeardownWithoutDanglingPointer) {
  setupThreadLocalSlot();
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-b";
  config.src_node_id = "node-b";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "b1");

  parent.reset();
  tunnel.reset();

  absl::flat_hash_map<std::string, size_t> after_close;
  registry->activeTunnels(after_close);
  EXPECT_TRUE(after_close.empty());
}

// Dropping the worker-local registry while a tunnel is still alive must not leave a dangling
// reference when the tunnel subsequently closes and is destroyed.
TEST_F(ReverseTunnelInitiatorExtensionTest, TunnelDestructionIsSafeAfterLocalRegistryDestroyed) {
  setupThreadLocalSlot();
  const size_t slot_index = thread_local_.data_.size() - 1;
  auto* registry = extension_->getLocalRegistry();
  ASSERT_NE(registry, nullptr);

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-c";
  config.src_node_id = "node-c";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "c1");

  absl::flat_hash_map<std::string, size_t> before_drop;
  registry->activeTunnels(before_drop);
  EXPECT_THAT(before_drop, UnorderedElementsAre(Pair("node-c:cluster-c:", 1)));

  // Destroy the thread-local registry while the tunnel is still alive. The fixture keeps its own
  // reference, so drop it too and check that nothing else keeps the registry alive.
  std::weak_ptr<DownstreamSocketThreadLocal> registry_observer = thread_local_registry_;
  thread_local_.data_[slot_index].reset();
  thread_local_registry_.reset();
  ASSERT_TRUE(registry_observer.expired());
  EXPECT_EQ(extension_->getLocalRegistry(), nullptr);

  // Closing and destroying the tunnel must safely observe the expired weak_ptr.
  tunnel.reset();
  parent.reset();
}

// Worker indices at or beyond active_tunnels.size() must trigger an ENVOY_BUG and be skipped.
TEST_F(ReverseTunnelInitiatorExtensionTest, ActiveTunnelsSkipsOutOfRangeWorkerIndex) {
  setupThreadLocalSlot();
  const size_t slot_index = thread_local_.data_.size() - 1;

  absl::InlinedVector<absl::flat_hash_map<std::string, size_t>, 3> active_tunnels(1);
  auto callback = [] {};

  NiceMock<Event::MockDispatcher> out_of_range{"worker_1"};
  thread_local_.data_[slot_index] =
      std::make_shared<DownstreamSocketThreadLocal>(out_of_range, *stats_scope_);
  EXPECT_ENVOY_BUG(extension_->activeTunnels(callback, active_tunnels),
                   "worker index 1 out of range for active_tunnels size 1");
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ActiveTunnelsSkipsNonWorkerAndUninitializedSlots) {
  setupThreadLocalSlot();
  const size_t slot_index = thread_local_.data_.size() - 1;

  absl::InlinedVector<absl::flat_hash_map<std::string, size_t>, 3> active_tunnels(1);
  bool callback_ran = false;
  auto callback = [&callback_ran] { callback_ran = true; };

  NiceMock<Event::MockDispatcher> main_dispatcher{"main_thread"};
  thread_local_.data_[slot_index] =
      std::make_shared<DownstreamSocketThreadLocal>(main_dispatcher, *stats_scope_);
  extension_->activeTunnels(callback, active_tunnels);
  EXPECT_TRUE(callback_ran);
  EXPECT_TRUE(active_tunnels[0].empty());

  callback_ran = false;
  thread_local_.data_[slot_index].reset();
  extension_->activeTunnels(callback, active_tunnels);
  EXPECT_TRUE(callback_ran);
  EXPECT_TRUE(active_tunnels[0].empty());
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ResultsReadyMergesAndStreamsPerWorkerMaps) {
  NiceMock<Server::MockAdminStream> admin_stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  ON_CALL(admin_stream, getDecoderFilterCallbacks()).WillByDefault(ReturnRef(decoder_callbacks));

  auto attached = std::make_shared<AttachedTunnelsRequest>(&admin_stream, 2);
  attached->active_tunnels[0]["node:cluster:"] = 2;
  attached->active_tunnels[0]["node:cluster:tenant"] = 1;
  attached->active_tunnels[1]["node:cluster:"] = 3;
  attached->active_tunnels[1]["other:cluster2:"] = 5;

  std::string streamed;
  EXPECT_CALL(decoder_callbacks, encodeData(_, true))
      .WillOnce(Invoke([&streamed](Buffer::Instance& data, bool) { streamed = data.toString(); }));

  attached->resultsReady();

  EXPECT_THAT(streamed, HasSubstr("node:cluster:: 5"));
  EXPECT_THAT(streamed, HasSubstr("node:cluster:tenant: 1"));
  EXPECT_THAT(streamed, HasSubstr("other:cluster2:: 5"));
  EXPECT_EQ(std::count(streamed.begin(), streamed.end(), '\n'), 3);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ResultsReadyStreamsEmptyBodyWhenNoTunnels) {
  NiceMock<Server::MockAdminStream> admin_stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  ON_CALL(admin_stream, getDecoderFilterCallbacks()).WillByDefault(ReturnRef(decoder_callbacks));

  auto attached = std::make_shared<AttachedTunnelsRequest>(&admin_stream, 1);

  Buffer::OwnedImpl captured;
  EXPECT_CALL(decoder_callbacks, encodeData(_, true))
      .WillOnce(Invoke([&captured](Buffer::Instance& data, bool) { captured.move(data); }));

  attached->resultsReady();
  EXPECT_EQ(captured.length(), 0);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, ResultsReadyNoOpsWhenStreamDestroyed) {
  NiceMock<Server::MockAdminStream> admin_stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  ON_CALL(admin_stream, getDecoderFilterCallbacks()).WillByDefault(ReturnRef(decoder_callbacks));

  auto attached = std::make_shared<AttachedTunnelsRequest>(&admin_stream, 1);
  attached->active_tunnels[0]["node:cluster:"] = 7;
  attached->admin_stream = nullptr;

  EXPECT_CALL(decoder_callbacks, encodeData(_, _)).Times(0);
  attached->resultsReady();
}

TEST_F(ReverseTunnelInitiatorExtensionTest, TunnelsHandlerGathersAndStreamsResult) {
  setupThreadLocalSlot();

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-a";
  config.src_node_id = "node-a";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "a1");

  NiceMock<Server::MockAdminStream> admin_stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  ON_CALL(admin_stream, getDecoderFilterCallbacks()).WillByDefault(ReturnRef(decoder_callbacks));

  EXPECT_CALL(admin_stream, setEndStreamOnComplete(false));
  std::function<void()> destroy_cb;
  EXPECT_CALL(admin_stream, addOnDestroyCallback(_)).WillOnce(SaveArg<0>(&destroy_cb));

  std::string streamed;
  EXPECT_CALL(decoder_callbacks, encodeData(_, true))
      .WillOnce(Invoke([&streamed](Buffer::Instance& data, bool) { streamed = data.toString(); }));

  EXPECT_CALL(thread_local_, runOnAllThreads(_, _))
      .WillOnce(Invoke(&thread_local_, &ThreadLocal::MockInstance::runOnAllThreads2));

  Http::TestResponseHeaderMapImpl headers;
  Buffer::OwnedImpl response;
  EXPECT_EQ(extension_->tunnelsHandler(headers, response, admin_stream), Http::Code::OK);
  EXPECT_TRUE(response.toString().empty());
  EXPECT_EQ(headers.getContentTypeValue(), "text/plain");

  EXPECT_EQ(streamed, "node-a:cluster-a:: 1\n");

  ASSERT_NE(destroy_cb, nullptr);
  destroy_cb();
}

TEST_F(ReverseTunnelInitiatorExtensionTest, TunnelsHandlerSkipsWriteOnClientDisconnect) {
  setupThreadLocalSlot();

  ReverseConnectionSocketConfig config;
  config.src_cluster_id = "cluster-a";
  config.src_node_id = "node-a";
  auto parent = createTestIOHandle(config);
  auto tunnel = createTunnelHandle(*parent, "a1");

  NiceMock<Server::MockAdminStream> admin_stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  ON_CALL(admin_stream, getDecoderFilterCallbacks()).WillByDefault(ReturnRef(decoder_callbacks));

  EXPECT_CALL(admin_stream, setEndStreamOnComplete(false));
  std::function<void()> destroy_cb;
  EXPECT_CALL(admin_stream, addOnDestroyCallback(_)).WillOnce(SaveArg<0>(&destroy_cb));

  EXPECT_CALL(decoder_callbacks, encodeData(_, _)).Times(0);
  EXPECT_CALL(thread_local_, runOnAllThreads(_, _))
      .WillOnce(
          Invoke([&destroy_cb](std::function<void()> worker_cb, std::function<void()> complete_cb) {
            worker_cb();
            destroy_cb();
            complete_cb();
          }));

  Http::TestResponseHeaderMapImpl headers;
  Buffer::OwnedImpl response;
  EXPECT_EQ(extension_->tunnelsHandler(headers, response, admin_stream), Http::Code::OK);
}

TEST_F(ReverseTunnelInitiatorExtensionTest, TunnelsHandlerRejectsZeroConcurrency) {
  context_.options_.concurrency_ = 0;

  NiceMock<Server::MockAdminStream> admin_stream;
  EXPECT_CALL(admin_stream, setEndStreamOnComplete(_)).Times(0);
  EXPECT_CALL(admin_stream, addOnDestroyCallback(_)).Times(0);

  Http::TestResponseHeaderMapImpl headers;
  Buffer::OwnedImpl response;
  EXPECT_EQ(extension_->tunnelsHandler(headers, response, admin_stream),
            Http::Code::ServiceUnavailable);
  EXPECT_THAT(response.toString(), HasSubstr("concurrency is zero"));
}

TEST_F(ReverseTunnelInitiatorExtensionTest, OnServerInitializedRegistersTunnelsHandler) {
  ON_CALL(server_, admin()).WillByDefault(Return(OptRef<Server::Admin>{server_.admin_}));

  Server::Admin::HandlerCb captured;
  EXPECT_CALL(server_.admin_, addHandler("/reverse_tunnel/tunnels", _, _, true, false, _))
      .WillOnce([&captured](const std::string&, const std::string&, Server::Admin::HandlerCb cb,
                            bool, bool, const Server::Admin::ParamDescriptorVec&) {
        captured = std::move(cb);
        return true;
      });

  extension_->onServerInitialized(server_);
  ASSERT_NE(captured, nullptr);

  NiceMock<Server::MockAdminStream> admin_stream;
  Http::TestResponseHeaderMapImpl headers;
  Buffer::OwnedImpl response;
  context_.options_.concurrency_ = 0;
  EXPECT_EQ(captured(headers, response, admin_stream), Http::Code::ServiceUnavailable);
}

// Verifies that a provider-backed handshake formatter (%FILE_CONTENT%) resolves to the file
// content on the worker thread that assembles the handshake request.
//
// %FILE_CONTENT% reads its value from a ThreadLocal slot populated via ThreadLocal::Slot::set(),
// which only reaches worker threads that are already registered with the ThreadLocal system. The
// test therefore mirrors the server's ordering: construct the extension, register the worker
// thread, then call onServerInitialized() to build the formatters. It uses a real
// ThreadLocal::InstanceImpl and a real worker OS thread because ThreadLocal storage is
// per-OS-thread, so the value must be read on the worker itself.
TEST(ReverseTunnelInitiatorExtensionFileContentTest, FileContentResolvesOnWorkerThread) {
  ThreadLocal::InstanceImpl tls;
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("test_main_thread");
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("test_worker_thread");

  Stats::IsolatedStoreImpl stats_store;
  Stats::ScopeSharedPtr scope = stats_store.createScope("test.");

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context, threadLocal()).WillByDefault(ReturnRef(tls));
  ON_CALL(context, mainThreadDispatcher()).WillByDefault(ReturnRef(*main_dispatcher));
  ON_CALL(context, api()).WillByDefault(ReturnRef(*api));
  ON_CALL(context, scope()).WillByDefault(ReturnRef(*scope));
  NiceMock<Server::MockInstance> server;

  // A static, present, non-empty token file.
  const std::string token = "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.reverse-tunnel-token";
  const std::string token_path =
      TestEnvironment::writeStringToFileForTest("reverse_tunnel_token.jwt", token);

  // Register the main thread first (as the server does before creating bootstrap extensions).
  tls.registerThread(*main_dispatcher, true);
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config;
  config.set_stat_prefix("reverse_connections");
  auto* hdr = config.mutable_http_handshake()->add_additional_headers();
  hdr->mutable_header()->set_key("authorization");
  hdr->mutable_header()->set_value(fmt::format("Bearer %FILE_CONTENT({})%", token_path));
  auto* formatter = config.mutable_http_handshake()->add_formatters();
  formatter->set_name("envoy.formatter.file_content");
  std::ignore = formatter->mutable_typed_config()->PackFrom(
      envoy::extensions::formatter::file_content::v3::FileContent());

  // Construct the extension. The handshake formatters are not built yet; onServerInitialized()
  // below builds them.
  auto extension = std::make_unique<ReverseTunnelInitiatorExtension>(context, config);

  // Register the worker thread after construction, as the ListenerManager does (workers register
  // after the bootstrap extensions are created).
  tls.registerThread(*worker_dispatcher, false);

  // Build the handshake formatters now that the worker is registered. This creates the
  // file_content provider's ThreadLocal slot and propagates its content to the worker thread.
  extension->onServerInitialized(server);
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  const HandshakeHeadersConstSharedPtr formatted =
      ReverseTunnelInitiatorExtensionPeer::formattedHeaders(*extension);
  ASSERT_NE(formatted, nullptr);
  ASSERT_EQ(formatted->size(), 1);

  // Evaluate the handshake header value on the real worker OS thread, exactly like the HTTP/1
  // handshake does on the worker dispatcher.
  std::string worker_value;
  Thread::ThreadPtr worker_thread = api->threadFactory().createThread([&]() {
    // Drain the dispatcher so the queued thread registration and slot set() posts are applied to
    // this OS thread's ThreadLocal storage.
    worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
    StreamInfo::StreamInfoImpl stream_info(api->timeSource(), nullptr,
                                           StreamInfo::FilterState::LifeSpan::Connection);
    worker_value = formatted->at(0).value_formatter->format({}, stream_info);
  });
  worker_thread->join();

  // The formatter resolves to the file content on the worker thread.
  EXPECT_EQ(worker_value, "Bearer " + token);

  // Destroy the provider on the main thread, then shut down ThreadLocal.
  extension.reset();
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

namespace {

// Test handshake configurator carrying a distinct response deadline so custom_handshake selection
// and timeout propagation are observable.
class TestInitiatorHandshakeConfigurator : public InitiatorHandshakeConfigurator {
public:
  explicit TestInitiatorHandshakeConfigurator(std::chrono::milliseconds timeout)
      : timeout_(timeout) {}

  std::unique_ptr<InitiatorHandshake> createHandshake(InitiatorHandshakeCallbacks&) const override {
    PANIC("not used by these tests");
  }

  std::chrono::milliseconds handshakeTimeout() const override { return timeout_; }

private:
  std::chrono::milliseconds timeout_;
};

// Test factory registered under a distinct name so custom_handshake selection can be observed.
// Its typed config type is distinct from the in-tree factories' types, which the factory registry
// requires within a category.
class TestInitiatorHandshakeConfiguratorFactory : public InitiatorHandshakeConfiguratorFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::config::core::v3::KeepaliveSettings>();
  }
  std::string name() const override { return "envoy.reverse_tunnel.initiator_handshake.test"; }

  absl::StatusOr<InitiatorHandshakeConfiguratorConstSharedPtr>
  createConfigurator(const Protobuf::Message& config,
                     Server::Configuration::ServerFactoryContext&) override {
    MessageUtil::downcastAndValidate<const envoy::config::core::v3::KeepaliveSettings&>(
        config, ProtobufMessage::getStrictValidationVisitor());
    return configurator_;
  }

  std::shared_ptr<TestInitiatorHandshakeConfigurator> configurator_{
      std::make_shared<TestInitiatorHandshakeConfigurator>(std::chrono::milliseconds{12345})};
};

} // namespace

// The default configuration installs the HTTP/1 handshake with the default response deadline.
TEST_F(ReverseTunnelInitiatorExtensionTest, DefaultHandshakeConfigurator) {
  ASSERT_NE(extension_->handshakeConfigurator(), nullptr);
  EXPECT_EQ(15000, extension_->handshakeTimeoutMs());
  EXPECT_EQ(std::chrono::milliseconds{15000},
            extension_->handshakeConfigurator()->handshakeTimeout());
}

// The http_handshake response deadline carries into the HTTP/1 handshake configurator.
TEST_F(ReverseTunnelInitiatorExtensionTest, HandshakeTimeoutOverride) {
  auto custom_config = config_;
  custom_config.mutable_http_handshake()->mutable_handshake_timeout()->set_seconds(25);
  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  EXPECT_EQ(25000, custom_extension->handshakeTimeoutMs());
  EXPECT_EQ(std::chrono::milliseconds{25000},
            custom_extension->handshakeConfigurator()->handshakeTimeout());
}

// A custom_handshake extension selects its factory by type URL and the response deadline comes from
// the factory's configurator.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeSelectsFactory) {
  TestInitiatorHandshakeConfiguratorFactory test_factory;
  Registry::InjectFactory<InitiatorHandshakeConfiguratorFactory> injection(test_factory);

  auto custom_config = config_;
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.test");
  envoy::config::core::v3::KeepaliveSettings keepalive;
  keepalive.mutable_timeout()->set_seconds(1);
  std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  EXPECT_EQ(test_factory.configurator_, custom_extension->handshakeConfigurator());
  EXPECT_EQ(12345, custom_extension->handshakeTimeoutMs());
}

// A custom handshake factory that returns no configurator is rejected at load.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeNullConfiguratorThrows) {
  TestInitiatorHandshakeConfiguratorFactory test_factory;
  test_factory.configurator_ = nullptr;
  Registry::InjectFactory<InitiatorHandshakeConfiguratorFactory> injection(test_factory);

  auto custom_config = config_;
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.test");
  envoy::config::core::v3::KeepaliveSettings keepalive;
  keepalive.mutable_timeout()->set_seconds(1);
  std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

  EXPECT_THROW_WITH_MESSAGE(
      std::ignore = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config),
      EnvoyException, "reverse_tunnel: the custom initiator handshake returned no configurator");
}

// A custom handshake timeout outside the range http_handshake allows is rejected at load.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeTimeoutOutOfRangeThrows) {
  for (const auto timeout : {std::chrono::milliseconds{0}, std::chrono::milliseconds{-1},
                             std::chrono::milliseconds{300001}}) {
    TestInitiatorHandshakeConfiguratorFactory test_factory;
    test_factory.configurator_ = std::make_shared<TestInitiatorHandshakeConfigurator>(timeout);
    Registry::InjectFactory<InitiatorHandshakeConfiguratorFactory> injection(test_factory);

    auto custom_config = config_;
    auto* custom = custom_config.mutable_custom_handshake();
    custom->set_name("envoy.reverse_tunnel.initiator_handshake.test");
    envoy::config::core::v3::KeepaliveSettings keepalive;
    keepalive.mutable_timeout()->set_seconds(1);
    std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

    EXPECT_THROW_WITH_MESSAGE(
        std::ignore = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config),
        EnvoyException,
        fmt::format("reverse_tunnel: the custom initiator handshake timeout must be in "
                    "(0s, 300s], got {}ms",
                    timeout.count()));
  }
}

// The built-in HTTP/1 handshake selected through custom_handshake takes its framing from its
// typed config.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeHttp1TypedConfigFraming) {
  auto custom_config = config_;
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.http1");
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface::HttpHandshakeConfig http_config;
  http_config.set_request_path("/explicit");
  http_config.set_use_http_upgrade(true);
  http_config.mutable_handshake_timeout()->set_seconds(25);
  auto* header = http_config.add_additional_headers()->mutable_header();
  header->set_key("x-explicit");
  header->set_value("value");
  std::ignore = custom->mutable_typed_config()->PackFrom(http_config);

  auto extension = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  const auto* http1 =
      dynamic_cast<const Http1HandshakeConfigurator*>(extension->handshakeConfigurator().get());
  ASSERT_NE(http1, nullptr);
  EXPECT_EQ(http1->framingForTest().request_path, "/explicit");
  EXPECT_TRUE(http1->framingForTest().use_http_upgrade);
  ASSERT_EQ(http1->framingForTest().additional_headers.size(), 1);
  EXPECT_EQ(http1->framingForTest().additional_headers[0].header().key(), "x-explicit");
  EXPECT_EQ(25000, extension->handshakeTimeoutMs());
}

// Formatted headers are only built for http_handshake, so the HTTP/1 typed config rejects them.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeHttp1TypedConfigFormattersThrow) {
  auto custom_config = config_;
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.http1");
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface::HttpHandshakeConfig http_config;
  auto* formatter = http_config.add_formatters();
  formatter->set_name("envoy.formatter.test");
  std::ignore =
      formatter->mutable_typed_config()->PackFrom(envoy::config::core::v3::KeepaliveSettings());
  std::ignore = custom->mutable_typed_config()->PackFrom(http_config);

  EXPECT_THROW_WITH_MESSAGE(
      std::ignore = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config),
      EnvoyException,
      "reverse_tunnel: custom_handshake typed_config for "
      "'envoy.reverse_tunnel.initiator_handshake.http1' does not support formatters");
}

// A typed_config type that no initiator handshake factory registers is rejected.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeUnknownFactoryTypeThrows) {
  auto custom_config = config_;
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.unknown");
  std::ignore =
      custom->mutable_typed_config()->PackFrom(envoy::config::core::v3::KeepaliveSettings());

  EXPECT_THROW_WITH_MESSAGE(
      std::ignore = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config),
      EnvoyException,
      "Didn't find a registered implementation for "
      "'envoy.reverse_tunnel.initiator_handshake.unknown' with type URL: "
      "'envoy.config.core.v3.KeepaliveSettings'");
}

// custom_handshake and http_handshake cannot both be set.
TEST_F(ReverseTunnelInitiatorExtensionTest, CustomHandshakeWithHttpHandshakeThrows) {
  auto custom_config = config_;
  custom_config.mutable_http_handshake()->set_request_path("/explicit");
  auto* custom = custom_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.initiator_handshake.http1");
  std::ignore = custom->mutable_typed_config()->PackFrom(
      envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
          DownstreamReverseConnectionSocketInterface::HttpHandshakeConfig());

  EXPECT_THROW_WITH_MESSAGE(
      std::ignore = std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config),
      EnvoyException,
      "reverse_tunnel: custom_handshake cannot be set together with http_handshake");
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
