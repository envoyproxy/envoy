#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "envoy/api/io_error.h"
#include "envoy/buffer/buffer.h"
#include "envoy/event/file_event.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"
#include "envoy/router/string_accessor.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/stream_info/uint64_accessor.h"

#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"

#include "test/mocks/access_log/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/reverse_tunnel_reporting_service/reporter.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Contains;
using testing::ElementsAre;
using testing::Eq;
using testing::IsSupersetOf;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

class TestUpstreamSocketManager : public testing::Test {
protected:
  std::unique_ptr<TestScopedStaticReloadableFeaturesRuntime> listener_drain_runtime_;

  void setListenerDrainGuard(bool enabled) {
    listener_drain_runtime_.reset();
    listener_drain_runtime_ = std::make_unique<TestScopedStaticReloadableFeaturesRuntime>(
        std::vector<std::pair<std::string, bool>>{{"reverse_tunnel_listener_drain", enabled}});
  }

  TestUpstreamSocketManager() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));

    // Create the config.
    config_.set_stat_prefix("test_prefix");

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelAcceptor>(context_);

    // Create the extension.
    extension_ =
        std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);

    // Set up mock dispatcher with default expectations.
    EXPECT_CALL(dispatcher_, createTimer_(_))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
    EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());

    auto time_sys = std::make_unique<Event::SimulatedTimeSystem>();
    time_sys->setMonotonicTime(std::chrono::milliseconds(1000));
    dispatcher_.time_system_ = std::move(time_sys);

    // Create the socket manager with real extension.
    socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());
  }

  void TearDown() override {
    tls_registry_.reset();
    socket_manager_.reset();
    extension_.reset();
    socket_interface_.reset();
  }

  // Helper methods to access private members (friend class works for these methods).
  void verifyInitialState() {
    EXPECT_EQ(socket_manager_->accepted_reverse_connections_.size(), 0);
    EXPECT_EQ(socket_manager_->fd_to_node_map_.size(), 0);
    EXPECT_EQ(socket_manager_->fd_to_socket_it_map_.size(), 0);
    EXPECT_EQ(socket_manager_->node_to_cluster_map_.size(), 0);
    EXPECT_EQ(socket_manager_->cluster_to_node_info_map_.size(), 0);
  }

  bool verifyFDToNodeMap(int fd) { return socket_manager_->fd_to_node_map_.contains(fd); }

  bool verifyFDToClusterMap(int fd) { return socket_manager_->fd_to_cluster_map_.contains(fd); }

  bool verifyFDToEventMap(int fd) { return socket_manager_->fd_to_event_map_.contains(fd); }

  bool verifyFDToTimerMap(int fd) { return socket_manager_->fd_to_timer_map_.contains(fd); }

  size_t getFDToEventMapSize() { return socket_manager_->fd_to_event_map_.size(); }
  size_t getFDToTimerMapSize() { return socket_manager_->fd_to_timer_map_.size(); }
  size_t getFDToPingSendTimerMapSize() {
    return socket_manager_->fd_to_ping_send_timer_map_.size();
  }

  bool verifyFDToPingSendTimerMap(int fd) {
    return socket_manager_->fd_to_ping_send_timer_map_.find(fd) !=
           socket_manager_->fd_to_ping_send_timer_map_.end();
  }

  bool verifyFDToPingIntervalMap(int fd) {
    return socket_manager_->fd_to_ping_interval_map_.contains(fd);
  }
  size_t getFDToPingIntervalMapSize() { return socket_manager_->fd_to_ping_interval_map_.size(); }
  std::chrono::milliseconds pingIntervalFor(int fd) {
    return socket_manager_->fd_to_ping_interval_map_.at(fd);
  }
  void erasePingInterval(int fd) { socket_manager_->fd_to_ping_interval_map_.erase(fd); }

  bool verifyFDToPingMissesMap(int fd) { return socket_manager_->fd_to_ping_misses_.contains(fd); }
  bool verifyFDToUnansweredPingsMap(int fd) {
    return socket_manager_->fd_to_unanswered_pings_.contains(fd);
  }
  bool verifyFDToPartialPingMap(int fd) {
    return socket_manager_->fd_to_partial_ping_.contains(fd);
  }

  bool verifyFDToSocketItMap(int fd) {
    return socket_manager_->fd_to_socket_it_map_.find(fd) !=
           socket_manager_->fd_to_socket_it_map_.end();
  }
  size_t getFDToSocketItMapSize() { return socket_manager_->fd_to_socket_it_map_.size(); }

  bool verifyFDToStartTimeMap(int fd) {
    return socket_manager_->fd_to_start_time_map_.find(fd) !=
           socket_manager_->fd_to_start_time_map_.end();
  }
  size_t getFDToStartTimeMapSize() { return socket_manager_->fd_to_start_time_map_.size(); }

  uint32_t getNodeToActiveFdCount(const std::string& node_id) {
    auto it = socket_manager_->node_to_active_fd_count_.find(node_id);
    return (it != socket_manager_->node_to_active_fd_count_.end()) ? it->second : 0;
  }

  size_t verifyAcceptedReverseConnectionsMap(const std::string& node_id) {
    auto it = socket_manager_->accepted_reverse_connections_.find(node_id);
    if (it == socket_manager_->accepted_reverse_connections_.end()) {
      return 0;
    }
    return it->second.size();
  }

  std::string getNodeToClusterMapping(const std::string& node_id) {
    auto it = socket_manager_->node_to_cluster_map_.find(node_id);
    if (it == socket_manager_->node_to_cluster_map_.end()) {
      return "";
    }
    return it->second;
  }

  std::vector<std::string> getClusterToNodeMapping(const std::string& cluster_id) {
    auto it = socket_manager_->cluster_to_node_info_map_.find(cluster_id);
    if (it == socket_manager_->cluster_to_node_info_map_.end()) {
      return {};
    }
    return it->second.nodes;
  }

  size_t getNodeToClusterMapSize() { return socket_manager_->node_to_cluster_map_.size(); }
  size_t getClusterToNodeMapSize() { return socket_manager_->cluster_to_node_info_map_.size(); }
  size_t getAcceptedReverseConnectionsSize() {
    return socket_manager_->accepted_reverse_connections_.size();
  }

  // Helper methods for the new test cases.
  void addNodeToClusterMapping(const std::string& node_id, const std::string& cluster_id) {
    socket_manager_->node_to_cluster_map_[node_id] = cluster_id;
    socket_manager_->cluster_to_node_info_map_[cluster_id].nodes.push_back(node_id);
  }

  void removeFDToClusterMapping(int fd) { socket_manager_->fd_to_cluster_map_.erase(fd); }

  // Helper to create a mock socket with proper address setup.
  Network::ConnectionSocketPtr createMockSocket(int fd = 123,
                                                const std::string& local_addr = "127.0.0.1:8080",
                                                const std::string& remote_addr = "127.0.0.1:9090") {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();

    // Parse local address (IP:port format).
    auto local_colon_pos = local_addr.find(':');
    std::string local_ip = local_addr.substr(0, local_colon_pos);
    uint32_t local_port = std::stoi(local_addr.substr(local_colon_pos + 1));
    auto local_address = Network::Utility::parseInternetAddressNoThrow(local_ip, local_port);

    // Parse remote address (IP:port format).
    auto remote_colon_pos = remote_addr.find(':');
    std::string remote_ip = remote_addr.substr(0, remote_colon_pos);
    uint32_t remote_port = std::stoi(remote_addr.substr(remote_colon_pos + 1));
    auto remote_address = Network::Utility::parseInternetAddressNoThrow(remote_ip, remote_port);

    // Create a mock IO handle and set it up.
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    auto* mock_io_handle_ptr = mock_io_handle.get();
    EXPECT_CALL(*mock_io_handle_ptr, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_ptr));

    // Store the mock_io_handle in the socket.
    socket->io_handle_ = std::move(mock_io_handle);

    // Set up connection info provider with the desired addresses.
    socket->connection_info_provider_->setLocalAddress(local_address);
    socket->connection_info_provider_->setRemoteAddress(remote_address);

    return socket;
  }

  Network::ConnectionSocketPtr addActiveSocket(const std::string& node_id,
                                               const std::string& cluster_id, int fd) {
    socket_manager_->addConnectionSocket(node_id, cluster_id, createMockSocket(fd),
                                         std::chrono::seconds(30));
    auto socket = socket_manager_->getConnectionSocket(node_id);
    EXPECT_NE(socket, nullptr);
    return socket;
  }

  // Helper to get sockets for a node.
  std::list<Network::ConnectionSocketPtr>& getSocketsForNode(const std::string& node_id) {
    return socket_manager_->accepted_reverse_connections_[node_id];
  }

  // Helper to manipulate node connection count for rebalancing tests.
  void setNodeConnCount(UpstreamSocketManager* manager, const std::string& node_id, int count) {
    manager->node_to_conn_count_map_[node_id] = count;
  }

  int getNodeConnCount(UpstreamSocketManager* manager, const std::string& node_id) {
    auto it = manager->node_to_conn_count_map_.find(node_id);
    return (it != manager->node_to_conn_count_map_.end()) ? it->second : 0;
  }

  // Wire up TLS so extension_->getLocalRegistry() returns a real registry,
  // then swap in mock histograms for recording verification.
  void setupTLSWithMockHistograms() {
    tls_registry_ = std::make_shared<UpstreamSocketThreadLocal>(dispatcher_, *extension_);
    auto tls_slot = ThreadLocal::TypedSlot<UpstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);
    tls_slot->set([registry = tls_registry_](Event::Dispatcher&) { return registry; });
    extension_->setTestOnlyTLSRegistry(std::move(tls_slot));

    tls_registry_->cx_upgrade_time_ = &mock_cx_upgrade_time_;
    tls_registry_->cx_idle_expire_time_ = &mock_cx_idle_expire_time_;
  }

  const Protobuf::Struct& lifecycleMetadata(const StreamInfo::StreamInfo& stream_info) const {
    return stream_info.dynamicMetadata().filter_metadata().at(
        std::string(kAccessLogMetadataNamespace));
  }

  std::string filterStateString(const StreamInfo::StreamInfo& stream_info,
                                absl::string_view key) const {
    const auto* accessor = stream_info.filterState().getDataReadOnly<Router::StringAccessor>(key);
    return accessor != nullptr ? std::string(accessor->asString()) : "";
  }

  uint64_t filterStateUint64(const StreamInfo::StreamInfo& stream_info,
                             absl::string_view key) const {
    const auto* accessor =
        stream_info.filterState().getDataReadOnly<StreamInfo::UInt64Accessor>(key);
    return accessor != nullptr ? accessor->value() : 0;
  }

  OptRef<const MonotonicTime> findStartTime(int fd) { return socket_manager_->findStartTime(fd); }

  // Arms or disarms the timer that waits for the response to fd's ping.
  void setPingResponseTimer(int fd, bool armed) {
    Event::Timer& timer = *socket_manager_->fd_to_timer_map_.at(fd);
    if (armed) {
      timer.enableTimer(std::chrono::seconds(15));
    } else {
      timer.disableTimer();
    }
  }

  // Expects each idle close counter at its count in `expected`, and every other one at zero.
  void expectIdleCloses(const absl::flat_hash_map<std::string, uint64_t>& expected) {
    for (absl::string_view reason :
         {kLifecycleCloseReasonIdlePeerClose, kLifecycleCloseReasonIdleReadError,
          kLifecycleCloseReasonIdlePingWriteFailure, kLifecycleCloseReasonIdlePingTimeout,
          kLifecycleCloseReasonIdleUnexpectedData}) {
      const std::string stat_name = absl::StrCat("test_scope.test_prefix.idle_close.", reason);
      const auto counter = TestUtility::findCounter(stats_store_, stat_name);
      ASSERT_NE(counter, nullptr) << stat_name;
      const auto it = expected.find(reason);
      EXPECT_EQ(counter->value(), it == expected.end() ? 0 : it->second) << stat_name;
    }
  }

  // Records the event and the close_reason of every lifecycle log the extension emits.
  void recordLifecycleLogs() {
    lifecycle_log_ = std::make_shared<NiceMock<AccessLog::MockInstance>>();
    ON_CALL(*lifecycle_log_, log(_, _))
        .WillByDefault(
            [this](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
              const auto& fields = lifecycleMetadata(stream_info).fields();
              lifecycle_events_.push_back(fields.at("event").string_value());
              if (const auto it = fields.find("close_reason"); it != fields.end()) {
                close_reasons_.push_back(it->second.string_value());
              }
            });
    extension_->setTestOnlyAccessLogs({lifecycle_log_});
  }

  // Feeds `fd` one read of `data` through the idle ping read path.
  void readOnIdleSocket(int fd, const std::string& data) {
    NiceMock<Network::MockIoHandle> io_handle;
    EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(io_handle, read(_, _))
        .WillOnce([&](Buffer::Instance& buffer, std::optional<uint64_t>) {
          buffer.add(data);
          return Api::IoCallUint64Result{data.size(), Api::IoError::none()};
        });
    socket_manager_->onPingResponse(io_handle);
  }

  NiceMock<Network::MockIoHandle>& idleIoHandle(const std::string& node_id) {
    return dynamic_cast<NiceMock<Network::MockIoHandle>&>(
        getSocketsForNode(node_id).front()->ioHandle());
  }

  std::shared_ptr<NiceMock<AccessLog::MockInstance>> lifecycle_log_;
  std::vector<std::string> lifecycle_events_;
  std::vector<std::string> close_reasons_;

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_;

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<ReverseTunnelAcceptorExtension> extension_;
  std::unique_ptr<UpstreamSocketManager> socket_manager_;

  std::shared_ptr<UpstreamSocketThreadLocal> tls_registry_;
  NiceMock<Stats::MockHistogram> mock_cx_upgrade_time_;
  NiceMock<Stats::MockHistogram> mock_cx_idle_expire_time_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);
};

TEST_F(TestUpstreamSocketManager, CreateUpstreamSocketManager) {
  EXPECT_NE(socket_manager_, nullptr);
  auto socket_manager_no_extension = std::make_unique<UpstreamSocketManager>(dispatcher_, nullptr);
  EXPECT_NE(socket_manager_no_extension, nullptr);
}

TEST_F(TestUpstreamSocketManager, GetUpstreamExtension) {
  EXPECT_EQ(socket_manager_->getUpstreamExtension(), extension_.get());
  auto socket_manager_no_extension = std::make_unique<UpstreamSocketManager>(dispatcher_, nullptr);
  EXPECT_EQ(socket_manager_no_extension->getUpstreamExtension(), nullptr);
}

TEST_F(TestUpstreamSocketManager, AddConnectionSocketEmptyClusterId) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "";
  const std::chrono::seconds ping_interval(30);

  verifyInitialState();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  verifyInitialState();
  EXPECT_EQ(getFDToEventMapSize(), 0);
  EXPECT_EQ(getFDToTimerMapSize(), 0);

  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_EQ(retrieved_socket, nullptr);
}

TEST_F(TestUpstreamSocketManager, AddConnectionSocketEmptyNodeId) {
  auto socket = createMockSocket(456);
  const std::string node_id = "";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  verifyInitialState();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  verifyInitialState();
  EXPECT_EQ(getFDToEventMapSize(), 0);
  EXPECT_EQ(getFDToTimerMapSize(), 0);

  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_EQ(retrieved_socket, nullptr);
}

TEST_F(TestUpstreamSocketManager, SetupLogPreservesOriginalIdentifiersWithTenantIsolation) {
  socket_manager_->setTenantIsolationEnabled(true);
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 123;
  auto socket = createMockSocket(fd, "10.0.0.1:8080", "10.0.0.2:9090");

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::TcpUpstreamConnected);
        EXPECT_THAT(
            metadata.fields(),
            IsSupersetOf(StructMatchers(
                IsStructString("event", std::string(kLifecycleEventTunnelSetup)),
                IsStructString("node_id", "node-a"), IsStructString("cluster_id", "cluster-a"),
                IsStructString("tenant_id", "tenant-a"),
                IsStructString("socket_state", std::string(kLifecycleSocketStateIdle)),
                IsStructNumber("fd", fd))));
        EXPECT_EQ(filterStateString(stream_info, kFilterStateNodeId), "node-a");
        EXPECT_EQ(filterStateString(stream_info, kFilterStateClusterId), "cluster-a");
        EXPECT_EQ(filterStateString(stream_info, kFilterStateTenantId), "tenant-a");
        EXPECT_EQ(filterStateUint64(stream_info, kFilterStateFd), fd);
      })
      .RetiresOnSaturation();

  socket_manager_->addConnectionSocket("node-a", "cluster-a", std::move(socket),
                                       std::chrono::seconds(30), false, "tenant-a");

  EXPECT_EQ(getNodeToClusterMapping("tenant-a:node-a"), "tenant-a:cluster-a");
  testing::Mock::VerifyAndClearExpectations(access_log.get());
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, SetupLogSurfacesInitiatorWorkerAndConnectionIds) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 124;
  auto socket = createMockSocket(fd, "10.0.0.1:8080", "10.0.0.2:9090");

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_THAT(metadata.fields(), IsSupersetOf(StructMatchers(
                                           IsStructString("initiator_worker_id", "worker_7"),
                                           IsStructString("initiator_connection_id", "9001"))));
        EXPECT_EQ(filterStateString(stream_info, kFilterStateInitiatorWorkerId), "worker_7");
        EXPECT_EQ(filterStateString(stream_info, kFilterStateInitiatorConnectionId), "9001");
      })
      .RetiresOnSaturation();

  socket_manager_->addConnectionSocket("node-a", "cluster-a", std::move(socket),
                                       std::chrono::seconds(30), false, "tenant-a",
                                       /*initiator_worker_id=*/"worker_7",
                                       /*initiator_connection_id=*/"9001");

  testing::Mock::VerifyAndClearExpectations(access_log.get());
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, SyntheticLifecycleLogDoesNotSetConnectionId) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        // Connection ID should not be set on synthetic lifecycle logs — the FD is
        // available in dynamic metadata instead, and FDs are not valid connection IDs
        // because they can be recycled by the OS.
        auto id = stream_info.downstreamAddressProvider().connectionID();
        EXPECT_FALSE(id.has_value());
      });

  auto socket = createMockSocket(42);
  socket_manager_->addConnectionSocket("node-1", "cluster-1", std::move(socket),
                                       std::chrono::seconds(30));

  testing::Mock::VerifyAndClearExpectations(access_log.get());
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, HandoffAndCloseLogsUseLifecycleMetadata) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 456;
  auto socket = createMockSocket(fd, "10.0.0.1:8081", "10.0.0.2:9091");

  testing::InSequence sequence;
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::TcpUpstreamConnected);
        EXPECT_THAT(metadata.fields(),
                    Contains(IsStructString("event", std::string(kLifecycleEventTunnelSetup))));
      });
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::UpstreamPoolReady);
        EXPECT_THAT(
            metadata.fields(),
            IsSupersetOf(StructMatchers(
                IsStructString("event", std::string(kLifecycleEventSocketHandoff)),
                IsStructString("handoff_kind", std::string(kLifecycleHandoffKindPoolToUpstream)),
                IsStructString("socket_state", std::string(kLifecycleSocketStateHandedOff)))));
      });
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::UpstreamEnd);
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventTunnelClosed)),
                        IsStructString("close_reason",
                                       StreamInfo::LocalCloseReasons::get().Http2PingTimeout),
                        IsStructString("socket_state", std::string(kLifecycleSocketStateInUse)))));
      });

  socket_manager_->addConnectionSocket("node-b", "cluster-b", std::move(socket),
                                       std::chrono::seconds(30), false, "tenant-b");
  auto handed_off_socket = socket_manager_->getConnectionSocket("node-b");
  ASSERT_NE(handed_off_socket, nullptr);
  socket_manager_->setCloseReason(fd, StreamInfo::LocalCloseReasons::get().Http2PingTimeout);
  socket_manager_->markSocketDead(fd);
}

TEST_F(TestUpstreamSocketManager, GetClusterForNode) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                       std::chrono::seconds(30));

  EXPECT_EQ(socket_manager_->getClusterForNode(node_id), cluster_id);
  EXPECT_EQ(socket_manager_->getClusterForNode("unknown-node"), "");
}

TEST_F(TestUpstreamSocketManager, AddAndGetMultipleSocketsSameNode) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  auto socket3 = createMockSocket(789);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  verifyInitialState();

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_TRUE(verifyFDToNodeMap(456));
  EXPECT_TRUE(verifyFDToClusterMap(456));

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket3), ping_interval);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 3);
  EXPECT_TRUE(verifyFDToNodeMap(789));
  EXPECT_TRUE(verifyFDToClusterMap(789));

  EXPECT_EQ(getFDToEventMapSize(), 3);
  EXPECT_EQ(getFDToTimerMapSize(), 3);

  auto retrieved_socket1 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket1, nullptr);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);

  auto retrieved_socket2 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket2, nullptr);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);

  auto retrieved_socket3 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket3, nullptr);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);

  auto retrieved_socket4 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_EQ(retrieved_socket4, nullptr);
}

TEST_F(TestUpstreamSocketManager, AddAndGetSocketsMultipleNodes) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node1 = "node1";
  const std::string node2 = "node2";
  const std::string cluster1 = "cluster1";
  const std::string cluster2 = "cluster2";
  const std::chrono::seconds ping_interval(30);

  verifyInitialState();

  socket_manager_->addConnectionSocket(node1, cluster1, std::move(socket1), ping_interval);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 1);
  EXPECT_EQ(getNodeToClusterMapping(node1), cluster1);

  socket_manager_->addConnectionSocket(node2, cluster2, std::move(socket2), ping_interval);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node2), 1);
  EXPECT_EQ(getNodeToClusterMapping(node1), cluster1);
  EXPECT_EQ(getNodeToClusterMapping(node2), cluster2);

  EXPECT_EQ(getFDToEventMapSize(), 2);
  EXPECT_EQ(getFDToTimerMapSize(), 2);

  auto retrieved_socket1 = socket_manager_->getConnectionSocket(node1);
  EXPECT_NE(retrieved_socket1, nullptr);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 0);

  auto retrieved_socket2 = socket_manager_->getConnectionSocket(node2);
  EXPECT_NE(retrieved_socket2, nullptr);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node2), 0);
}

TEST_F(TestUpstreamSocketManager, GetConnectionSocketEmpty) {
  auto socket = socket_manager_->getConnectionSocket("non-existent-node");
  EXPECT_EQ(socket, nullptr);
}

TEST_F(TestUpstreamSocketManager, CleanStaleNodeEntryWithActiveSockets) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 1);

  socket_manager_->cleanStaleNodeEntry(node_id);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 1);
}

TEST_F(TestUpstreamSocketManager, FileEventAndTimerCleanup) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);

  EXPECT_EQ(getFDToEventMapSize(), 2);
  EXPECT_EQ(getFDToTimerMapSize(), 2);

  auto retrieved_socket1 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket1, nullptr);

  EXPECT_FALSE(verifyFDToEventMap(123));
  EXPECT_FALSE(verifyFDToTimerMap(123));

  auto retrieved_socket2 = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket2, nullptr);

  EXPECT_EQ(getFDToEventMapSize(), 0);
  EXPECT_EQ(getFDToTimerMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, MarkSocketNotPresentDead) {
  socket_manager_->markSocketDead(999);
  socket_manager_->markSocketDead(-1);
  socket_manager_->markSocketDead(0);
}

TEST_F(TestUpstreamSocketManager, MarkIdleSocketDead) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));

  socket_manager_->markSocketDead(123);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
  EXPECT_FALSE(verifyFDToEventMap(123));
  EXPECT_FALSE(verifyFDToTimerMap(123));

  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket, nullptr);
}

TEST_F(TestUpstreamSocketManager, MarkUsedSocketDead) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));

  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket, nullptr);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);
  // After getConnectionSocket, fd mappings should still exist for the used socket.
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));

  socket_manager_->markSocketDead(123);

  // Verify cleanStaleNodeEntry was called by checking all mappings are cleaned up.
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  auto cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 0);
  EXPECT_EQ(getAcceptedReverseConnectionsSize(), 0);
}

TEST_F(TestUpstreamSocketManager, MarkSocketDeadTriggerCleanup) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);
  auto cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 1);

  socket_manager_->markSocketDead(123);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 0);
  EXPECT_EQ(getAcceptedReverseConnectionsSize(), 0);
}

TEST_F(TestUpstreamSocketManager, MarkSocketDeadMultipleSockets) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  auto socket3 = createMockSocket(789);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket3), ping_interval,
                                       false);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 3);
  EXPECT_EQ(getFDToEventMapSize(), 3);
  EXPECT_EQ(getFDToTimerMapSize(), 3);

  socket_manager_->markSocketDead(123);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_EQ(getFDToEventMapSize(), 2);
  EXPECT_EQ(getFDToTimerMapSize(), 2);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
  EXPECT_FALSE(verifyFDToEventMap(123));
  EXPECT_FALSE(verifyFDToTimerMap(123));
  EXPECT_TRUE(verifyFDToNodeMap(456));
  EXPECT_TRUE(verifyFDToClusterMap(456));
  EXPECT_TRUE(verifyFDToNodeMap(789));
  EXPECT_TRUE(verifyFDToClusterMap(789));

  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);

  socket_manager_->markSocketDead(456);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_FALSE(verifyFDToNodeMap(456));
  EXPECT_FALSE(verifyFDToClusterMap(456));
  EXPECT_FALSE(verifyFDToEventMap(456));
  EXPECT_FALSE(verifyFDToTimerMap(456));
  EXPECT_TRUE(verifyFDToNodeMap(789));
  EXPECT_TRUE(verifyFDToClusterMap(789));

  socket_manager_->markSocketDead(789);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);
  EXPECT_FALSE(verifyFDToNodeMap(789));
  EXPECT_FALSE(verifyFDToClusterMap(789));
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  EXPECT_EQ(getAcceptedReverseConnectionsSize(), 0);
  EXPECT_EQ(getFDToEventMapSize(), 0);
  EXPECT_EQ(getFDToTimerMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, SendPingForConnectionWriteSuccess) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
  EXPECT_EQ(getFDToPingSendTimerMapSize(), 2);

  auto& sockets = getSocketsForNode(node_id);
  auto* mock_io_handle1 =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets.front()->ioHandle());

  EXPECT_CALL(*mock_io_handle1, write(_))
      .WillRepeatedly([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        buffer.drain(buffer.length());
        return Api::IoCallUint64Result{0, Network::IoSocketError::getIoSocketEagainError()};
      });

  // Ping only one connection -- the other remains untouched.
  socket_manager_->sendPingForConnection(123);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);
}

TEST_F(TestUpstreamSocketManager, SendPingForConnectionWriteFailure) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 2);

  auto& sockets = getSocketsForNode(node_id);
  auto* mock_io_handle1 =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets.front()->ioHandle());
  auto* mock_io_handle2 =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets.back()->ioHandle());

  EXPECT_CALL(*mock_io_handle1, write(_))
      .Times(1)
      .WillRepeatedly([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        buffer.drain(buffer.length());
        return Api::IoCallUint64Result{0, Network::IoSocketError::create(ECONNRESET)};
      });

  socket_manager_->sendPingForConnection(123);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 1);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
  EXPECT_FALSE(verifyFDToPingSendTimerMap(123));
  EXPECT_TRUE(verifyFDToNodeMap(456));
  EXPECT_TRUE(verifyFDToClusterMap(456));
  EXPECT_TRUE(verifyFDToPingSendTimerMap(456));
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);
  EXPECT_EQ(getAcceptedReverseConnectionsSize(), 1);

  EXPECT_CALL(*mock_io_handle2, write(_))
      .Times(1)
      .WillRepeatedly([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        buffer.drain(buffer.length());
        return Api::IoCallUint64Result{0, Network::IoSocketError::create(EPIPE)};
      });

  socket_manager_->sendPingForConnection(456);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
  EXPECT_FALSE(verifyFDToNodeMap(456));
  EXPECT_FALSE(verifyFDToClusterMap(456));
  EXPECT_FALSE(verifyFDToPingSendTimerMap(456));
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  EXPECT_EQ(getAcceptedReverseConnectionsSize(), 0);
}

TEST_F(TestUpstreamSocketManager, SendPingForConnectionStaleNodeCleanup) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);

  const std::string node1 = "node1";
  const std::string node2 = "node2";

  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node1, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node2, cluster_id, std::move(socket2), ping_interval);

  auto& sockets_node1 = getSocketsForNode(node1);
  auto& sockets_node2 = getSocketsForNode(node2);

  auto* mock_io_handle1 =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets_node1.front()->ioHandle());
  auto* mock_io_handle2 =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets_node2.front()->ioHandle());

  EXPECT_CALL(*mock_io_handle1, write(_))
      .Times(1)
      .WillOnce([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        buffer.drain(buffer.length());
        return Api::IoCallUint64Result{0, Network::IoSocketError::create(ECONNRESET)};
      });

  EXPECT_CALL(*mock_io_handle2, write(_))
      .Times(1)
      .WillOnce([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        buffer.drain(buffer.length());
        return Api::IoCallUint64Result{0, Network::IoSocketError::getIoSocketEagainError()};
      });

  // Ping each connection individually.
  socket_manager_->sendPingForConnection(123);
  socket_manager_->sendPingForConnection(456);

  // Node1 should be cleaned up (write failure), node2 should remain.
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node2), 1);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToNodeMap(456));
}

TEST_F(TestUpstreamSocketManager, OnPingResponseValidResponse) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  const std::string ping_response = "RPING";
  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce([&](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add(ping_response);
        return Api::IoCallUint64Result{ping_response.size(), Api::IoError::none()};
      });

  socket_manager_->onPingResponse(*mock_io_handle);

  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));
}

TEST_F(TestUpstreamSocketManager, OnPingResponseReadError) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce(Return(Api::IoCallUint64Result{0, Network::IoSocketError::create(ECONNRESET)}));

  socket_manager_->onPingResponse(*mock_io_handle);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
}

// An edge raised by bytes an earlier read took finds nothing, which leaves the socket and its
// partly read response alone.
TEST_F(TestUpstreamSocketManager, OnPingResponseWouldBlockKeepsTheSocketAndItsTail) {
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(123));
  EXPECT_CALL(io_handle, read(_, _))
      .Times(2)
      .WillRepeatedly([](Buffer::Instance&, std::optional<uint64_t>) {
        return Api::IoCallUint64Result{0, Network::IoSocketError::getIoSocketEagainError()};
      });
  // With no tail, nothing is kept.
  socket_manager_->onPingResponse(io_handle);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToPartialPingMap(123));

  readOnIdleSocket(123, "RPI");
  socket_manager_->onPingResponse(io_handle);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToPartialPingMap(123));
  EXPECT_FALSE(verifyFDToPingMissesMap(123));

  // Without the kept tail, these bytes would be a miss.
  readOnIdleSocket(123, "NG");
  EXPECT_FALSE(verifyFDToPingMissesMap(123));
  EXPECT_TRUE(verifyFDToNodeMap(123));
}

TEST_F(TestUpstreamSocketManager, OnPingResponseConnectionClosed) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce(Return(Api::IoCallUint64Result{0, Api::IoError::none()}));

  socket_manager_->onPingResponse(*mock_io_handle);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
}

TEST_F(TestUpstreamSocketManager, OnPingResponseInvalidData) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  const std::string invalid_response = "INVALID_DATA";
  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce([&](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add(invalid_response);
        return Api::IoCallUint64Result{invalid_response.size(), Api::IoError::none()};
      });

  // First invalid response should increment miss count but not immediately remove the fd.
  socket_manager_->onPingResponse(*mock_io_handle);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));

  // Simulate two more timeouts to cross the default threshold (3).
  socket_manager_->onPingTimeout(123);
  socket_manager_->onPingTimeout(123);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));
}

TEST_F(TestUpstreamSocketManager, NodeToActiveFdCountTracking) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  auto socket3 = createMockSocket(789);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  EXPECT_EQ(getNodeToActiveFdCount(node_id), 0);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 1);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 2);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket3), ping_interval);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 3);

  // getConnectionSocket removes from idle pool but FD stays in fd_to_node_map_ (used socket),
  // so counter should NOT decrement.
  auto retrieved = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved, nullptr);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 3);

  // markSocketDead on an idle socket should decrement.
  socket_manager_->markSocketDead(456);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 2);

  // markSocketDead on the used socket (123) should also decrement.
  socket_manager_->markSocketDead(123);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 1);

  // markSocketDead on last socket should remove the entry.
  socket_manager_->markSocketDead(789);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 0);
}

// Exercises the public canAcceptConnection() accessor: it admits while the live per-node socket
// count is below the configured cap, rejects once the cap is reached, and follows add/death
// transitions. A cap of 0 (the default) rejects everything, which is why the filter only consults
// this when rate limiting is explicitly enabled.
TEST_F(TestUpstreamSocketManager, CanAcceptConnection) {
  const std::string node_id = "count-node";
  const std::string cluster_id = "count-cluster";
  const std::chrono::seconds ping_interval(30);

  // Default cap of 0 rejects every node, even unknown ones.
  EXPECT_FALSE(socket_manager_->canAcceptConnection("missing-node", ""));

  socket_manager_->setMaxConnectionsPerNode(2);

  // Unknown node is under the cap without inserting a map entry.
  EXPECT_TRUE(socket_manager_->canAcceptConnection("missing-node", ""));

  socket_manager_->addConnectionSocket(node_id, cluster_id, createMockSocket(201), ping_interval);
  EXPECT_TRUE(socket_manager_->canAcceptConnection(node_id, "")); // 1 < 2

  socket_manager_->addConnectionSocket(node_id, cluster_id, createMockSocket(202), ping_interval);
  EXPECT_FALSE(socket_manager_->canAcceptConnection(node_id, "")); // 2 is not < 2

  // Death of a socket frees capacity.
  socket_manager_->markSocketDead(201);
  EXPECT_TRUE(socket_manager_->canAcceptConnection(node_id, ""));

  socket_manager_->markSocketDead(202);
  EXPECT_TRUE(socket_manager_->canAcceptConnection(node_id, ""));
}

// With tenant isolation enabled the cap must be scoped per tenant, so the same node under a
// different tenant is tracked independently.
TEST_F(TestUpstreamSocketManager, CanAcceptConnectionWithTenantIsolation) {
  socket_manager_->setTenantIsolationEnabled(true);
  socket_manager_->setMaxConnectionsPerNode(1);
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket("node", "cluster", createMockSocket(301), ping_interval,
                                       false, "tenant-a");

  EXPECT_FALSE(socket_manager_->canAcceptConnection("node", "tenant-a")); // at cap for tenant-a
  EXPECT_TRUE(socket_manager_->canAcceptConnection("node", "tenant-b"));  // independent tenant
}

TEST_F(TestUpstreamSocketManager, CanAcceptConnectionWithPerFilterOverride) {
  const std::chrono::seconds ping_interval(30);

  // A bootstrap cap of 0 rejects every connection; a non-zero per-filter cap admits up to itself.
  EXPECT_FALSE(socket_manager_->canAcceptConnection("node-a", ""));
  EXPECT_TRUE(socket_manager_->canAcceptConnection("node-a", "", /*max_connections_override=*/2));

  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(401), ping_interval);
  EXPECT_TRUE(socket_manager_->canAcceptConnection("node-a", "", /*max_connections_override=*/2));
  EXPECT_FALSE(socket_manager_->canAcceptConnection("node-a", "", /*max_connections_override=*/1));

  // With a non-zero bootstrap cap, the per-filter override can raise or lower the effective limit.
  socket_manager_->setMaxConnectionsPerNode(1);
  EXPECT_FALSE(socket_manager_->canAcceptConnection("node-a", ""));
  EXPECT_TRUE(socket_manager_->canAcceptConnection("node-a", "", /*max_connections_override=*/2));

  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(402), ping_interval);
  EXPECT_FALSE(socket_manager_->canAcceptConnection("node-a", "", /*max_connections_override=*/2));
}

TEST_F(TestUpstreamSocketManager, SendTimerCleanupOnGetConnectionSocket) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  EXPECT_TRUE(verifyFDToPingSendTimerMap(123));
  EXPECT_EQ(getFDToPingSendTimerMapSize(), 1);

  auto retrieved = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved, nullptr);
  EXPECT_FALSE(verifyFDToPingSendTimerMap(123));
  EXPECT_EQ(getFDToPingSendTimerMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, SendTimerCleanupOnMarkSocketDead) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  EXPECT_TRUE(verifyFDToPingSendTimerMap(123));

  socket_manager_->markSocketDead(123);
  EXPECT_FALSE(verifyFDToPingSendTimerMap(123));
  EXPECT_EQ(getFDToPingSendTimerMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, SendPingForConnectionNonExistentFd) {
  // Should not crash when FD doesn't exist.
  socket_manager_->sendPingForConnection(999);
}

TEST_F(TestUpstreamSocketManager, GetConnectionSocketNoSocketsButValidMapping) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";

  addNodeToClusterMapping(node_id, cluster_id);

  auto socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_EQ(socket, nullptr);
}

TEST_F(TestUpstreamSocketManager, MarkSocketDeadInvalidSocketNotInPool) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  ASSERT_NE(retrieved_socket, nullptr);

  socket_manager_->markSocketDead(123);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));

  // Test inconsistent state where fd is in fd_to_node_map_ but not in fd_to_cluster_map_.
  const int fd_456 = 456;
  socket_manager_->addConnectionSocket(node_id, cluster_id, createMockSocket(fd_456),
                                       ping_interval);
  auto socket_without_cluster_mapping = socket_manager_->getConnectionSocket(node_id);
  ASSERT_NE(socket_without_cluster_mapping, nullptr);
  removeFDToClusterMapping(fd_456);
  ASSERT_FALSE(verifyFDToClusterMap(fd_456));

  // Mark socket dead without having fd_to_cluster_map_ entry.
  // This should log a warning, use node_to_cluster_map_ as fallback, and continue cleanup.
  socket_manager_->markSocketDead(fd_456);

  // Verify fd was removed from fd_to_node_map_ despite cluster map being missing initially.
  EXPECT_FALSE(verifyFDToNodeMap(fd_456));
  EXPECT_FALSE(verifyFDToClusterMap(fd_456));
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 0);
}

TEST_F(TestUpstreamSocketManager, MarkSocketDeadClusterFallbackLogic) {
  auto socket1 = createMockSocket(123);
  auto socket2 = createMockSocket(456);
  auto socket3 = createMockSocket(789);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Add three sockets to test both paths (preferred and fallback).
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket2), ping_interval);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket3), ping_interval);

  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));
  EXPECT_TRUE(verifyFDToNodeMap(456));
  EXPECT_TRUE(verifyFDToClusterMap(456));
  EXPECT_TRUE(verifyFDToNodeMap(789));
  EXPECT_TRUE(verifyFDToClusterMap(789));

  // Retrieve first socket. This removes it from idle pool but keeps fd mappings.
  auto retrieved_socket = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved_socket, nullptr);

  // Verify fd mappings still exist for the used socket.
  EXPECT_TRUE(verifyFDToNodeMap(123));
  EXPECT_TRUE(verifyFDToClusterMap(123));

  // Mark one idle socket dead.
  // Node-to-cluster mapping should still exist since socket 789 is idle and socket 123 is used.
  socket_manager_->markSocketDead(456);
  EXPECT_FALSE(verifyFDToNodeMap(456));
  EXPECT_FALSE(verifyFDToClusterMap(456));
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);

  // Mark the last idle socket dead.
  // Node-to-cluster mapping should still exist because there's a used socket (123).
  socket_manager_->markSocketDead(789);
  EXPECT_FALSE(verifyFDToNodeMap(789));
  EXPECT_FALSE(verifyFDToClusterMap(789));
  EXPECT_EQ(getNodeToClusterMapping(node_id), cluster_id);

  // Mark the used socket dead. This is the last socket for the cluster, so cleanStaleNodeEntry
  // should be called.
  socket_manager_->markSocketDead(123);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  EXPECT_FALSE(verifyFDToClusterMap(123));

  // Now all sockets are dead, so node-to-cluster mapping should be cleaned up.
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  auto cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 0);
}

// getNodeWithSocket tests.
TEST_F(TestUpstreamSocketManager, GetNodeWithSocketSkipsNodesWithoutIdleSockets) {
  const std::string draining = "draining-node";
  const std::string healthy = "healthy-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(draining, cluster_id, createMockSocket(123), ping_interval);
  socket_manager_->addConnectionSocket(healthy, cluster_id, createMockSocket(456), ping_interval);
  socket_manager_->addConnectionSocket(healthy, cluster_id, createMockSocket(789), ping_interval);

  // The draining node's only socket is in use: it stays in the cluster but has none idle.
  auto in_use = socket_manager_->getConnectionSocket(draining);
  ASSERT_NE(in_use, nullptr);
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 2);

  // Every pick goes to the node with idle sockets.
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), healthy);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), healthy);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), healthy);

  // With no idle socket anywhere, round-robin over nodes with non-draining sockets in use.
  ASSERT_NE(socket_manager_->getConnectionSocket(healthy), nullptr);
  ASSERT_NE(socket_manager_->getConnectionSocket(healthy), nullptr);
  const std::string first = socket_manager_->getNodeWithSocket(cluster_id);
  const std::string second = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_NE(first, second);
}

TEST_F(TestUpstreamSocketManager, IdlePreferenceAndFallbackExcludeDrainingNodes) {
  setListenerDrainGuard(true);
  const std::string cluster_id = "test-cluster";
  auto draining_socket = addActiveSocket("draining-node", cluster_id, 123);
  auto busy_socket = addActiveSocket("busy-node", cluster_id, 456);
  socket_manager_->addConnectionSocket("idle-node", cluster_id, createMockSocket(789),
                                       std::chrono::seconds(30));
  socket_manager_->markSocketDraining(123);

  // Skip the draining node and prefer an idle socket over a connection already in use.
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  auto idle_socket = socket_manager_->getConnectionSocket("idle-node");
  ASSERT_NE(idle_socket, nullptr);

  // Once all sockets are in use, the fallback may reuse either healthy node, but never the one
  // whose only tunnel received GOAWAY.
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "busy-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  socket_manager_->markSocketDraining(456);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");

  socket_manager_->markSocketDraining(789);
  EXPECT_TRUE(socket_manager_->getNodeWithSocket(cluster_id).empty());
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 3);
}

TEST_F(TestUpstreamSocketManager, GuardDisabledPreservesIdlePreferenceAndDrainingNodeFallback) {
  setListenerDrainGuard(false);
  const std::string cluster_id = "test-cluster";
  auto draining_socket = addActiveSocket("draining-node", cluster_id, 123);
  auto busy_socket = addActiveSocket("busy-node", cluster_id, 456);
  socket_manager_->addConnectionSocket("idle-node", cluster_id, createMockSocket(789),
                                       std::chrono::seconds(30));
  socket_manager_->markSocketDraining(123);

  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  auto idle_socket = socket_manager_->getConnectionSocket("idle-node");
  ASSERT_NE(idle_socket, nullptr);

  // Preserve the original round-robin fallback, including the node whose tunnel got GOAWAY.
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "draining-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "busy-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "idle-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("draining-node"), "draining-node");
  socket_manager_->markSocketDraining(456);
  socket_manager_->markSocketDraining(789);

  // Drain state is retained while disabled, so live toggles work in both directions.
  setListenerDrainGuard(true);
  EXPECT_TRUE(socket_manager_->getNodeWithSocket(cluster_id).empty());
  EXPECT_TRUE(socket_manager_->getNodeWithSocket("draining-node").empty());
  setListenerDrainGuard(false);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "draining-node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("draining-node"), "draining-node");
}

TEST_F(TestUpstreamSocketManager, GetNodeWithSocketClusterRoundRobin) {
  const std::string node1 = "test-node-1";
  const std::string node2 = "test-node-2";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Add 2 sockets for node1 and 1 socket for node2, both in the same cluster.
  auto socket1_node1 = createMockSocket(123);
  auto socket2_node1 = createMockSocket(456);
  auto socket1_node2 = createMockSocket(789);

  socket_manager_->addConnectionSocket(node1, cluster_id, std::move(socket1_node1), ping_interval);
  socket_manager_->addConnectionSocket(node1, cluster_id, std::move(socket2_node1), ping_interval);
  socket_manager_->addConnectionSocket(node2, cluster_id, std::move(socket1_node2), ping_interval);

  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 2);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node2), 1);

  // First call to getNodeWithSocket should return node1 (first in round-robin).
  std::string result1 = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result1, node1);

  // Use up one socket for node1 (now node1 has 1 idle, 1 used).
  auto retrieved_socket1 = socket_manager_->getConnectionSocket(node1);
  EXPECT_NE(retrieved_socket1, nullptr);

  // Second call to getNodeWithSocket should return node2 (next in round-robin).
  std::string result2 = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result2, node2);

  // Use up the socket for node2 (now node2 has 0 idle, 1 used).
  auto retrieved_socket2 = socket_manager_->getConnectionSocket(node2);
  EXPECT_NE(retrieved_socket2, nullptr);

  // State: node1: 1 idle, 1 used; node2: 0 idle, 1 used.
  // Verify cluster-node mappings are still present.
  auto cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 2);
  EXPECT_EQ(getNodeToClusterMapping(node1), cluster_id);
  EXPECT_EQ(getNodeToClusterMapping(node2), cluster_id);

  // Mark node1's used socket dead (FD 123).
  socket_manager_->markSocketDead(123);

  // Verify cluster-node mappings are still present (node1 still has 1 idle socket).
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 2);
  EXPECT_EQ(getNodeToClusterMapping(node1), cluster_id);

  // Third call to getNodeWithSocket should return node1 (continues round-robin).
  std::string result3 = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result3, node1);

  // Use up the last idle socket for node1 (now node1 has 0 idle, 1 used).
  auto retrieved_socket3 = socket_manager_->getConnectionSocket(node1);
  EXPECT_NE(retrieved_socket3, nullptr);

  // Mark it dead immediately.
  socket_manager_->markSocketDead(456);

  // Node1 now has no sockets, so it should be removed from cluster mappings.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 1);
  EXPECT_EQ(cluster_nodes[0], node2);
  EXPECT_EQ(getNodeToClusterMapping(node1), "");

  // Fourth call to getNodeWithSocket should return node2 (only node left).
  std::string result4 = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result4, node2);

  // Mark node2's socket dead (FD 789).
  socket_manager_->markSocketDead(789);

  // All nodes are gone, cluster should be empty.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 0);
  EXPECT_EQ(getNodeToClusterMapping(node2), "");

  // Fifth call to getNodeWithSocket should return cluster_id as-is (no nodes in cluster).
  std::string result5 = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result5, cluster_id);
}

TEST_F(TestUpstreamSocketManager, GetNodeWithSocketNodeIdLookup) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  auto socket1 = createMockSocket(123);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket1), ping_interval);

  // Key is a node ID. This should return it as-is.
  std::string result_for_node = socket_manager_->getNodeWithSocket(node_id);
  EXPECT_EQ(result_for_node, node_id);

  // Key doesn't exist in cluster map. This should return it as-is.
  const std::string non_existent_cluster = "non-existent-cluster";
  std::string result_for_non_existent = socket_manager_->getNodeWithSocket(non_existent_cluster);
  EXPECT_EQ(result_for_non_existent, non_existent_cluster);
}

TEST_F(TestUpstreamSocketManager, RoundRobinSkipsDrainingNodeWithActiveTunnel) {
  setListenerDrainGuard(true);
  const std::string cluster_id = "test-cluster";
  std::vector<Network::ConnectionSocketPtr> active_sockets;
  for (int i = 0; i < 3; ++i) {
    const std::string node_id = "node-" + std::to_string(i);
    active_sockets.push_back(addActiveSocket(node_id, cluster_id, 100 + i));
    EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node_id), 0);
    EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), node_id);
  }

  socket_manager_->markSocketDraining(101);

  // A draining connection remains alive for its existing streams, but no longer makes its node
  // eligible. The other nodes remain eligible even though all their sockets are handed off.
  EXPECT_EQ(getNodeToActiveFdCount("node-1"), 1);
  EXPECT_TRUE(verifyFDToNodeMap(101));
  ASSERT_NE(socket_manager_->getLifecycleInfo(101), nullptr);
  EXPECT_TRUE(socket_manager_->getLifecycleInfo(101)->handed_off_to_upstream);
  EXPECT_EQ(getNodeToClusterMapping("node-1"), cluster_id);
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 3);
  EXPECT_EQ(socket_manager_->getNodeWithSocket("node-1"), "");
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "node-0");
    EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "node-2");
  }

  socket_manager_->markSocketDraining(100);
  socket_manager_->markSocketDraining(102);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("node-0"), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("node-2"), "");
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 3);
}

TEST_F(TestUpstreamSocketManager, DrainEligibilityTracksTunnelLifecycle) {
  setListenerDrainGuard(true);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  socket_manager_->markSocketDraining(123);
  auto draining_socket = addActiveSocket(node_id, cluster_id, 123);
  auto healthy_socket = addActiveSocket(node_id, cluster_id, 124);

  socket_manager_->markSocketDraining(123);
  socket_manager_->markSocketDraining(123);
  socket_manager_->markSocketDraining(123);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 2);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), node_id);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), node_id);

  // Closing the remaining healthy tunnel must exclude the node even while the draining one lives.
  socket_manager_->markSocketDead(124);
  healthy_socket.reset();
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 1);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), "");

  healthy_socket = addActiveSocket(node_id, cluster_id, 124);
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 2);
  EXPECT_EQ(getClusterToNodeMapping(cluster_id).size(), 1);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), node_id);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), node_id);

  // Removing the old draining socket must not decrement the replacement's eligibility.
  socket_manager_->markSocketDead(123);
  socket_manager_->markSocketDead(123);
  draining_socket.reset();
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 1);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), node_id);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), node_id);

  socket_manager_->markSocketDraining(124);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "");
  socket_manager_->markSocketDead(124);
  healthy_socket.reset();
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 0);
  EXPECT_EQ(getNodeToClusterMapping(node_id), "");
  EXPECT_TRUE(getClusterToNodeMapping(cluster_id).empty());

  // A reused descriptor starts healthy and can be drained again.
  draining_socket = addActiveSocket(node_id, cluster_id, 123);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), node_id);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), node_id);

  socket_manager_->markSocketDraining(123);
  EXPECT_EQ(socket_manager_->getNodeWithSocket(cluster_id), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket(node_id), "");
  EXPECT_EQ(getNodeToActiveFdCount(node_id), 1);
}

TEST_F(TestUpstreamSocketManager, DrainingNodeEligibilityIsTenantScoped) {
  setListenerDrainGuard(true);
  socket_manager_->setTenantIsolationEnabled(true);
  socket_manager_->addConnectionSocket("node", "cluster", createMockSocket(123),
                                       std::chrono::seconds(30), true, "tenant-a");
  socket_manager_->addConnectionSocket("node", "cluster", createMockSocket(124),
                                       std::chrono::seconds(30), true, "tenant-b");
  auto tenant_a_socket = socket_manager_->getConnectionSocket("tenant-a:node");
  auto tenant_b_socket = socket_manager_->getConnectionSocket("tenant-b:node");
  ASSERT_NE(tenant_a_socket, nullptr);
  ASSERT_NE(tenant_b_socket, nullptr);

  socket_manager_->markSocketDraining(123);
  EXPECT_EQ(socket_manager_->getNodeWithSocket("tenant-a:cluster"), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("tenant-a:node"), "");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("tenant-b:cluster"), "tenant-b:node");
  EXPECT_EQ(socket_manager_->getNodeWithSocket("tenant-b:node"), "tenant-b:node");
  EXPECT_EQ(getNodeToActiveFdCount("tenant-a:node"), 1);
  EXPECT_EQ(getNodeToActiveFdCount("tenant-b:node"), 1);
}

// Test getNodeWithSocket with mixed calls with cluster ID and node ID.
TEST_F(TestUpstreamSocketManager, GetNodeWithSocketComprehensiveMixedCalls) {
  const std::string node1 = "test-node-1";
  const std::string node2 = "test-node-2";
  const std::string node3 = "test-node-3";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Initial state: Add sockets for 3 nodes in the same cluster.
  auto socket1_node1 = createMockSocket(100);
  auto socket2_node1 = createMockSocket(101);
  auto socket1_node2 = createMockSocket(200);
  auto socket1_node3 = createMockSocket(300);

  socket_manager_->addConnectionSocket(node1, cluster_id, std::move(socket1_node1), ping_interval);
  socket_manager_->addConnectionSocket(node1, cluster_id, std::move(socket2_node1), ping_interval);
  socket_manager_->addConnectionSocket(node2, cluster_id, std::move(socket1_node2), ping_interval);
  socket_manager_->addConnectionSocket(node3, cluster_id, std::move(socket1_node3), ping_interval);

  // State: node1: 2 idle, node2: 1 idle, node3: 1 idle.
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node1), 2);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node2), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(node3), 1);

  // Call with cluster_id should return node1 (first in round-robin).
  std::string result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node1);

  // Call with node1 should return node1 as-is.
  result = socket_manager_->getNodeWithSocket(node1);
  EXPECT_EQ(result, node1);

  // Call with node2 should return node2 as-is.
  result = socket_manager_->getNodeWithSocket(node2);
  EXPECT_EQ(result, node2);

  // Use up one socket for node1 (state: node1: 1 idle, 1 used).
  auto used_socket1 = socket_manager_->getConnectionSocket(node1);
  EXPECT_NE(used_socket1, nullptr);

  // Call with cluster_id should return node2 (next in round-robin).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node2);

  // Call with non-existent cluster should return it as-is.
  result = socket_manager_->getNodeWithSocket("non-existent-cluster");
  EXPECT_EQ(result, "non-existent-cluster");

  // Use up socket for node2 (state: node2: 0 idle, 1 used).
  auto used_socket2 = socket_manager_->getConnectionSocket(node2);
  EXPECT_NE(used_socket2, nullptr);

  // Call with cluster_id should return node3 (next in round-robin).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node3);

  // Call with node2 (which has only used socket) should still return node2 as-is.
  result = socket_manager_->getNodeWithSocket(node2);
  EXPECT_EQ(result, node2);

  // Mark node3's idle socket dead (FD 300).
  socket_manager_->markSocketDead(300);

  // State: node1: 1 idle, 1 used; node2: 0 idle, 1 used; node3: removed.
  // Call with cluster_id should return node1 (wraps around in round-robin).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node1);

  // Verify node3 is removed from cluster.
  auto cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 2);

  // Call with node3 (which is now removed) should return node3 as-is.
  result = socket_manager_->getNodeWithSocket(node3);
  EXPECT_EQ(result, node3);

  // Use up node1's last idle socket (state: node1: 0 idle, 2 used).
  auto used_socket3 = socket_manager_->getConnectionSocket(node1);
  EXPECT_NE(used_socket3, nullptr);

  // Call with cluster_id should return node2 (next in round-robin, skips node1 as it cycles).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node2);

  // Call with cluster_id again should return node1 (continues round-robin).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node1);

  // Both nodes still have used sockets, so cluster should have both.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 2);

  // Mark node1's first used socket dead (FD 100).
  socket_manager_->markSocketDead(100);

  // State: node1: 0 idle, 1 used; node2: 0 idle, 1 used.
  // Call with cluster_id should return node2 (next in round-robin).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node2);

  // Verify both nodes still in cluster.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 2);

  // Mark node1's last socket dead (FD 101).
  socket_manager_->markSocketDead(101);

  // State: node1: removed; node2: 0 idle, 1 used.
  // Verify node1 is removed from cluster.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 1);
  EXPECT_EQ(cluster_nodes[0], node2);

  // Call with cluster_id should return node2 (only node left).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, node2);

  // Call with node1 (which is removed) should still return node1 as-is.
  result = socket_manager_->getNodeWithSocket(node1);
  EXPECT_EQ(result, node1);

  // Mark node2's last socket dead (FD 200).
  socket_manager_->markSocketDead(200);

  // State: All nodes removed, cluster is empty.
  cluster_nodes = getClusterToNodeMapping(cluster_id);
  EXPECT_EQ(cluster_nodes.size(), 0);

  // Call with cluster_id should return cluster_id as-is (no nodes in cluster).
  result = socket_manager_->getNodeWithSocket(cluster_id);
  EXPECT_EQ(result, cluster_id);

  // Call with node1 should still return node1 as-is.
  result = socket_manager_->getNodeWithSocket(node1);
  EXPECT_EQ(result, node1);

  // Call with node2 should still return node2 as-is.
  result = socket_manager_->getNodeWithSocket(node2);
  EXPECT_EQ(result, node2);
}

// Checks that the dead socket is reported to the extension.
// Inject a mock reporter and expect that it receives the data about the dead socket.
TEST_F(TestUpstreamSocketManager, MarkSocketDeadCallsReportDisconnection) {
  socket_manager_.reset();

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_with_reporter;

  // Add the mock reporter to the config.
  auto* reporter_cfg = config_with_reporter.mutable_reporter_config();
  reporter_cfg->set_name(MOCK_REPORTER);
  Protobuf::StringValue noop_config;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(noop_config);

  NiceMock<MockReporterFactory> reporter_factory;
  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  NiceMock<MockReverseTunnelReporter>* reporter_ptr = nullptr;
  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();
    reporter_ptr = reporter.get();
    return reporter;
  });

  extension_ = std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_,
                                                                config_with_reporter);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());

  const int fd = 200;
  const std::string node_id = "node";
  const std::string cluster_id = "cluster";

  auto socket = createMockSocket(fd);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                       std::chrono::seconds(30), /*rebalanced=*/false);

  ASSERT_NE(reporter_ptr, nullptr);
  EXPECT_CALL(*reporter_ptr, reportDisconnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                                      testing::Eq(fd)));
  socket_manager_->markSocketDead(fd);
}

TEST_F(TestUpstreamSocketManager, OnGoAwayCallsReportGoAway) {
  socket_manager_.reset();

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_with_reporter;
  auto* reporter_cfg = config_with_reporter.mutable_reporter_config();
  reporter_cfg->set_name(MOCK_REPORTER);
  Protobuf::StringValue noop_config;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(noop_config);

  NiceMock<MockReporterFactory> reporter_factory;
  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  NiceMock<MockReverseTunnelReporter>* reporter_ptr = nullptr;
  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();
    reporter_ptr = reporter.get();
    return reporter;
  });

  extension_ = std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_,
                                                                config_with_reporter);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());

  const int fd = 201;
  const std::string node_id = "node";
  const std::string cluster_id = "cluster";

  auto socket = createMockSocket(fd);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                       std::chrono::seconds(30), /*rebalanced=*/false);

  ASSERT_NE(reporter_ptr, nullptr);
  EXPECT_CALL(*reporter_ptr,
              reportGoAwayEvent(testing::Eq(node_id), testing::Eq(cluster_id), testing::Eq(fd)));
  socket_manager_->onGoAway(fd);
}

TEST_F(TestUpstreamSocketManager, OnGoAwayWithoutExtension) {
  socket_manager_.reset();
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, nullptr);

  const int fd = 204;
  auto socket = createMockSocket(fd);
  socket_manager_->addConnectionSocket("node", "cluster", std::move(socket),
                                       std::chrono::seconds(30), /*rebalanced=*/false);
  socket_manager_->onGoAway(fd);
  EXPECT_EQ(socket_manager_->getNodeWithSocket("cluster"), "node");
  EXPECT_EQ(getNodeToActiveFdCount("node"), 1);
}

TEST_F(TestUpstreamSocketManager, MarkSocketDeadAndOnGoAwayAreDistinct) {
  socket_manager_.reset();

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_with_reporter;
  auto* reporter_cfg = config_with_reporter.mutable_reporter_config();
  reporter_cfg->set_name(MOCK_REPORTER);
  Protobuf::StringValue noop_config;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(noop_config);

  NiceMock<MockReporterFactory> reporter_factory;
  Registry::InjectFactory<ReverseTunnelReporterFactory> reporter_injector(reporter_factory);

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  NiceMock<MockReverseTunnelReporter>* reporter_ptr = nullptr;
  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter = std::make_unique<NiceMock<MockReverseTunnelReporter>>();
    reporter_ptr = reporter.get();
    return reporter;
  });

  extension_ = std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_,
                                                                config_with_reporter);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());

  const int fd = 202;
  const std::string node_id = "node";
  const std::string cluster_id = "cluster";

  auto socket = createMockSocket(fd);
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket),
                                       std::chrono::seconds(30), /*rebalanced=*/false);

  ASSERT_NE(reporter_ptr, nullptr);
  EXPECT_CALL(*reporter_ptr,
              reportGoAwayEvent(testing::Eq(node_id), testing::Eq(cluster_id), testing::Eq(fd)));
  socket_manager_->onGoAway(fd);
  EXPECT_CALL(*reporter_ptr, reportDisconnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                                      testing::Eq(fd)));
  socket_manager_->markSocketDead(fd);
}

// Socket Rebalancing Tests.

// Separate fixture because rebalancing requires 3 socket managers with named dispatchers (set in
// constructor initialization list). Merging would pollute static socket_managers_ state for all
// tests.
class TestUpstreamSocketManagerRebalancing : public testing::Test {
protected:
  TestUpstreamSocketManagerRebalancing()
      : dispatcher1_("worker_0"), dispatcher2_("worker_1"), dispatcher3_("worker_2") {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));

    // Create the config.
    config_.set_stat_prefix("test_prefix");

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelAcceptor>(context_);

    // Create the extension.
    extension_ =
        std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);

    // Set up default expectations for all dispatchers.
    setupDispatcher(dispatcher1_);
    setupDispatcher(dispatcher2_);
    setupDispatcher(dispatcher3_);

    // Create 3 socket managers (one per worker thread).
    socket_manager1_ = std::make_unique<UpstreamSocketManager>(dispatcher1_, extension_.get());
    socket_manager2_ = std::make_unique<UpstreamSocketManager>(dispatcher2_, extension_.get());
    socket_manager3_ = std::make_unique<UpstreamSocketManager>(dispatcher3_, extension_.get());
  }

  void setupDispatcher(NiceMock<Event::MockDispatcher>& dispatcher) {
    EXPECT_CALL(dispatcher, createTimer_(_))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
    EXPECT_CALL(dispatcher, createFileEvent_(_, _, _, _))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  }

  void TearDown() override {
    socket_manager1_.reset();
    socket_manager2_.reset();
    socket_manager3_.reset();
    extension_.reset();
    socket_interface_.reset();
  }

  // Helper to manipulate node connection count for rebalancing tests.
  void setNodeConnCount(UpstreamSocketManager* manager, const std::string& node_id, int count) {
    manager->node_to_conn_count_map_[node_id] = count;
  }

  int getNodeConnCount(UpstreamSocketManager* manager, const std::string& node_id) {
    auto it = manager->node_to_conn_count_map_.find(node_id);
    return (it != manager->node_to_conn_count_map_.end()) ? it->second : 0;
  }

  bool hasNodeConnCount(UpstreamSocketManager* manager, const std::string& node_id) {
    return manager->node_to_conn_count_map_.contains(node_id);
  }

  void decrementIdleCountForTest(UpstreamSocketManager* manager, const std::string& node_id) {
    manager->decrementIdleCount(node_id);
  }

  size_t verifyAcceptedReverseConnectionsMap(UpstreamSocketManager* manager,
                                             const std::string& node_id) {
    auto it = manager->accepted_reverse_connections_.find(node_id);
    if (it == manager->accepted_reverse_connections_.end()) {
      return 0;
    }
    return it->second.size();
  }

  // Helper to create a mock socket with proper address setup.
  Network::ConnectionSocketPtr createMockSocket(int fd = 123,
                                                const std::string& local_addr = "127.0.0.1:8080",
                                                const std::string& remote_addr = "127.0.0.1:9090") {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();

    // Parse local address (IP:port format).
    auto local_colon_pos = local_addr.find(':');
    std::string local_ip = local_addr.substr(0, local_colon_pos);
    uint32_t local_port = std::stoi(local_addr.substr(local_colon_pos + 1));
    auto local_address = Network::Utility::parseInternetAddressNoThrow(local_ip, local_port);

    // Parse remote address (IP:port format).
    auto remote_colon_pos = remote_addr.find(':');
    std::string remote_ip = remote_addr.substr(0, remote_colon_pos);
    uint32_t remote_port = std::stoi(remote_addr.substr(remote_colon_pos + 1));
    auto remote_address = Network::Utility::parseInternetAddressNoThrow(remote_ip, remote_port);

    // Create a mock IO handle and set it up.
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    auto* mock_io_handle_ptr = mock_io_handle.get();
    EXPECT_CALL(*mock_io_handle_ptr, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_ptr));

    // Store the mock_io_handle in the socket.
    socket->io_handle_ = std::move(mock_io_handle);

    // Set up connection info provider with the desired addresses.
    socket->connection_info_provider_->setLocalAddress(local_address);
    socket->connection_info_provider_->setRemoteAddress(remote_address);

    return socket;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;

  NiceMock<Event::MockDispatcher> dispatcher1_;
  NiceMock<Event::MockDispatcher> dispatcher2_;
  NiceMock<Event::MockDispatcher> dispatcher3_;

  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<ReverseTunnelAcceptorExtension> extension_;

  std::unique_ptr<UpstreamSocketManager> socket_manager1_;
  std::unique_ptr<UpstreamSocketManager> socket_manager2_;
  std::unique_ptr<UpstreamSocketManager> socket_manager3_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);
};

TEST_F(TestUpstreamSocketManagerRebalancing, RebalanceToLeastLoadedWorker) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Set up connection counts: worker1 has 5, worker2 has 0, worker3 has 3.
  setNodeConnCount(socket_manager1_.get(), node_id, 5);
  setNodeConnCount(socket_manager2_.get(), node_id, 0);
  setNodeConnCount(socket_manager3_.get(), node_id, 3);

  // Track which dispatcher's post() was called.
  bool dispatcher1_post_called = false;
  bool dispatcher2_post_called = false;
  bool dispatcher3_post_called = false;

  // Mock post() on dispatcher2 (the least loaded) to execute the lambda.
  EXPECT_CALL(dispatcher2_, post(_)).WillOnce([&](Event::PostCb callback) {
    dispatcher2_post_called = true;
    callback(); // Execute the lambda immediately.
  });

  // Mock post() on other dispatchers (should not be called).
  EXPECT_CALL(dispatcher1_, post(_)).WillRepeatedly([&](Event::PostCb callback) {
    dispatcher1_post_called = true;
    callback();
  });

  EXPECT_CALL(dispatcher3_, post(_)).WillRepeatedly([&](Event::PostCb callback) {
    dispatcher3_post_called = true;
    callback();
  });

  // Create socket and add it to worker1 (with rebalanced = false to trigger rebalancing).
  auto socket = createMockSocket(123);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                                        false /* rebalanced */);

  // Verify that post() was called on dispatcher2 (least loaded).
  EXPECT_FALSE(dispatcher1_post_called);
  EXPECT_TRUE(dispatcher2_post_called);
  EXPECT_FALSE(dispatcher3_post_called);

  // Verify socket was added to socket_manager2, not socket_manager1.
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 0);

  // Verify connection count was incremented on the target worker.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 5);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 1); // Incremented from 0 to 1.
  EXPECT_EQ(getNodeConnCount(socket_manager3_.get(), node_id), 3);
}

TEST_F(TestUpstreamSocketManagerRebalancing, RebalancedSocketKeepsSkipDetailedStats) {
  socket_manager1_.reset();
  socket_manager2_.reset();
  socket_manager3_.reset();
  config_.set_enable_detailed_stats(true);
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  socket_manager1_ = std::make_unique<UpstreamSocketManager>(dispatcher1_, extension_.get());
  socket_manager2_ = std::make_unique<UpstreamSocketManager>(dispatcher2_, extension_.get());
  socket_manager3_ = std::make_unique<UpstreamSocketManager>(dispatcher3_, extension_.get());
  const auto has_gauge = [&](const std::string& substr) {
    for (const auto& gauge : stats_store_.gauges()) {
      if (gauge->name().find(substr) != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  // Worker 2 is the least loaded for both nodes, so worker 1 forwards each socket to it.
  for (const std::string node_id : {"skip-node", "normal-node"}) {
    setNodeConnCount(socket_manager1_.get(), node_id, 5);
    setNodeConnCount(socket_manager3_.get(), node_id, 3);
  }
  EXPECT_CALL(dispatcher2_, post(_)).Times(2).WillRepeatedly([](Event::PostCb callback) {
    callback();
  });

  socket_manager1_->addConnectionSocket("skip-node", "skip-cluster", createMockSocket(123),
                                        std::chrono::seconds(30), false /* rebalanced */, "", "",
                                        "", false, /*skip_detailed_stats=*/true);
  socket_manager1_->addConnectionSocket("normal-node", "normal-cluster", createMockSocket(124),
                                        std::chrono::seconds(30), false /* rebalanced */, "", "",
                                        "", false, /*skip_detailed_stats=*/false);
  ASSERT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), "skip-node"), 1);
  ASSERT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), "normal-node"), 1);

  EXPECT_FALSE(has_gauge("skip-node"));
  EXPECT_FALSE(has_gauge("skip-cluster"));
  EXPECT_TRUE(has_gauge("normal-node"));

  socket_manager2_->markSocketDead(123);
  EXPECT_FALSE(has_gauge("skip-node"));
  socket_manager2_->markSocketDead(124);
}

TEST_F(TestUpstreamSocketManagerRebalancing, NoRebalancingWhenCurrentWorkerIsLeastLoaded) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Set up connection counts: worker1 has 0 (least loaded), worker2 has 3, worker3 has 5.
  setNodeConnCount(socket_manager1_.get(), node_id, 0);
  setNodeConnCount(socket_manager2_.get(), node_id, 3);
  setNodeConnCount(socket_manager3_.get(), node_id, 5);

  // Mock post() on all dispatchers (should not be called since no rebalancing needed).
  EXPECT_CALL(dispatcher1_, post(_)).Times(0);

  EXPECT_CALL(dispatcher2_, post(_)).Times(0);

  EXPECT_CALL(dispatcher3_, post(_)).Times(0);

  // Create socket and add it to worker1 (with rebalanced = false to trigger check).
  auto socket = createMockSocket(123);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                                        false /* rebalanced */);

  // Verify socket was added to socket_manager1 directly.
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 0);

  // Verify connection count was incremented on worker1.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1); // Incremented from 0 to 1.
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 3);
  EXPECT_EQ(getNodeConnCount(socket_manager3_.get(), node_id), 5);
}

TEST_F(TestUpstreamSocketManagerRebalancing, RebalancingWithNewNode) {
  const std::string node_id = "new-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Set up connection counts for different node: worker1 has 10, worker2 has 5, worker3 has 8.
  setNodeConnCount(socket_manager1_.get(), "other-node", 10);
  setNodeConnCount(socket_manager2_.get(), "other-node", 5);
  setNodeConnCount(socket_manager3_.get(), "other-node", 8);

  // New node has no entries, so all workers have count 0 for it.
  // Worker1 should be selected as it's the first one with count 0.

  // Mock post() should not be called since worker1 is calling addConnectionSocket.
  EXPECT_CALL(dispatcher1_, post(_)).Times(0);
  EXPECT_CALL(dispatcher2_, post(_)).Times(0);
  EXPECT_CALL(dispatcher3_, post(_)).Times(0);

  // Create socket and add it to worker1 (with rebalanced = false).
  auto socket = createMockSocket(789);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                                        false /* rebalanced */);

  // Verify socket was added to socket_manager1 directly (it's the least loaded for this node).
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 0);

  // Verify connection count was incremented on worker1 for the new node.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(getNodeConnCount(socket_manager3_.get(), node_id), 0);
  EXPECT_FALSE(hasNodeConnCount(socket_manager2_.get(), node_id));
  EXPECT_FALSE(hasNodeConnCount(socket_manager3_.get(), node_id));
}

TEST_F(TestUpstreamSocketManagerRebalancing, RebalancingSkippedWhenAlreadyRebalanced) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Set up connection counts: worker3 has 10, worker1 and worker2 have 0.
  setNodeConnCount(socket_manager1_.get(), node_id, 0);
  setNodeConnCount(socket_manager2_.get(), node_id, 0);
  setNodeConnCount(socket_manager3_.get(), node_id, 10);

  // Mock post() should not be called since rebalanced = true.
  EXPECT_CALL(dispatcher1_, post(_)).Times(0);
  EXPECT_CALL(dispatcher2_, post(_)).Times(0);
  EXPECT_CALL(dispatcher3_, post(_)).Times(0);

  // Create socket and add it to worker3 with rebalanced = true (skip rebalancing).
  auto socket = createMockSocket(999);
  socket_manager3_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                                        true /* rebalanced */);

  // Verify socket was added to socket_manager3 directly (rebalancing was skipped).
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 1);

  // Verify connection count. This should not be incremented by pickLeastLoadedSocketManager.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 0);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(getNodeConnCount(socket_manager3_.get(), node_id), 10);
}

TEST_F(TestUpstreamSocketManagerRebalancing, MainThreadExcludedFromRebalancing) {
  // Create a socket manager on a "main_thread" dispatcher. It should not be
  // registered in the static socket_managers_ list and therefore never receive
  // rebalanced sockets.
  NiceMock<Event::MockDispatcher> main_dispatcher("main_thread");
  setupDispatcher(main_dispatcher);
  auto main_socket_manager =
      std::make_unique<UpstreamSocketManager>(main_dispatcher, extension_.get());

  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Make all worker managers heavily loaded so the main_thread manager would
  // be selected as the least loaded target if it were registered.
  setNodeConnCount(socket_manager1_.get(), node_id, 100);
  setNodeConnCount(socket_manager2_.get(), node_id, 100);
  setNodeConnCount(socket_manager3_.get(), node_id, 100);

  // post() must never be called on the main_thread dispatcher.
  EXPECT_CALL(main_dispatcher, post(_)).Times(0);

  // All workers are tied at 100, so the socket stays on the calling manager
  // (worker_0 / socket_manager1_). No post() on any dispatcher.
  EXPECT_CALL(dispatcher1_, post(_)).Times(0);
  EXPECT_CALL(dispatcher2_, post(_)).Times(0);
  EXPECT_CALL(dispatcher3_, post(_)).Times(0);

  auto socket = createMockSocket(555);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                                        false /* rebalanced */);

  // Socket stays on worker_0, not moved to main_thread despite it having 0 connections.
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(main_socket_manager.get(), node_id), 0);

  // Verify connection count was incremented only on worker_0.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 101);
  EXPECT_EQ(getNodeConnCount(main_socket_manager.get(), node_id), 0);
}

TEST_F(TestUpstreamSocketManagerRebalancing, RebalanceToWorkerWithFewestIdleSockets) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);
  for (auto* dispatcher : {&dispatcher1_, &dispatcher2_, &dispatcher3_}) {
    EXPECT_CALL(*dispatcher, post(_)).WillRepeatedly(Invoke([](Event::PostCb cb) { cb(); }));
  }

  // One idle socket per worker.
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1001), ping_interval,
                                        false /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1002), ping_interval,
                                        false /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1003), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 1);

  // Worker 1 hands its socket to a request; the replacement goes back to worker 1.
  ASSERT_NE(socket_manager1_->getConnectionSocket(node_id), nullptr);
  socket_manager2_->addConnectionSocket(node_id, cluster_id, createMockSocket(1004), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 1);

  // Worker 3's idle socket dies; the replacement goes back to worker 3.
  socket_manager3_->markSocketDead(1003);
  socket_manager2_->addConnectionSocket(node_id, cluster_id, createMockSocket(1005), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 1);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 1);

  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager3_.get(), node_id), 1);

  socket_manager1_->markSocketDead(1001);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);

  socket_manager1_->addConnectionSocket(node_id, "", createMockSocket(1006), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);
}

TEST_F(TestUpstreamSocketManagerRebalancing, SkippedSocketsDoNotChangeRebalancingCounts) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1101), ping_interval,
                                        true /* rebalanced */);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));

  ASSERT_NE(socket_manager1_->getConnectionSocket(node_id), nullptr);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));

  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1102), ping_interval,
                                        true /* rebalanced */);
  socket_manager1_->markSocketDead(1102);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));
}

TEST_F(TestUpstreamSocketManagerRebalancing, MixedListenersOnlyCountRebalancedSockets) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1104), ping_interval,
                                        true /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1103), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);

  ASSERT_NE(socket_manager1_->getConnectionSocket(node_id), nullptr);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1105), ping_interval,
                                        true /* rebalanced */);
  socket_manager1_->markSocketDead(1105);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);
  socket_manager1_->markSocketDead(1103);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));
}

TEST_F(TestUpstreamSocketManagerRebalancing, MissingIdleCountReportsBug) {
  EXPECT_ENVOY_BUG(decrementIdleCountForTest(socket_manager1_.get(), "missing-node"),
                   "no idle count to decrement for node missing-node");
}

TEST_F(TestUpstreamSocketManagerRebalancing, DifferentExtensionIsExcludedFromRebalancing) {
  NiceMock<Event::MockDispatcher> other_dispatcher("other_worker");
  setupDispatcher(other_dispatcher);
  UpstreamSocketManager other_manager(other_dispatcher, nullptr);
  const std::string node_id = "test-node";
  setNodeConnCount(socket_manager1_.get(), node_id, 1);
  setNodeConnCount(socket_manager2_.get(), node_id, 1);
  setNodeConnCount(socket_manager3_.get(), node_id, 1);
  EXPECT_CALL(other_dispatcher, post(_)).Times(0);

  socket_manager1_->addConnectionSocket(node_id, "test-cluster", createMockSocket(1401),
                                        std::chrono::seconds(30), false /* rebalanced */);

  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 2);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(&other_manager, node_id), 0);
}

TEST_F(TestUpstreamSocketManagerRebalancing, SocketInFlightCountsForItsTarget) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);
  Event::PostCb held_handoff;
  EXPECT_CALL(dispatcher2_, post(_)).WillOnce([&held_handoff](Event::PostCb callback) {
    held_handoff = std::move(callback);
  });
  EXPECT_CALL(dispatcher3_, post(_)).WillOnce(Invoke([](Event::PostCb callback) { callback(); }));

  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1301), ping_interval,
                                        false /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1302), ping_interval,
                                        false /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1303), ping_interval,
                                        false /* rebalanced */);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 0);
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager3_.get(), node_id), 1);

  ASSERT_TRUE(held_handoff);
  held_handoff();
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap(socket_manager2_.get(), node_id), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), node_id), 1);
}

TEST_F(TestUpstreamSocketManagerRebalancing, TenantCountsRemainIsolatedAfterCheckoutAndDeath) {
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);
  const std::string tenant_a_node =
      ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-a", node_id);
  const std::string tenant_b_node =
      ReverseConnectionUtility::buildTenantScopedIdentifier("tenant-b", node_id);
  for (auto* manager : {socket_manager1_.get(), socket_manager2_.get(), socket_manager3_.get()}) {
    manager->setTenantIsolationEnabled(true);
  }
  EXPECT_CALL(dispatcher2_, post(_)).WillOnce(Invoke([](Event::PostCb callback) { callback(); }));

  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1201), ping_interval,
                                        false /* rebalanced */, "tenant-a");
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1202), ping_interval,
                                        false /* rebalanced */, "tenant-b");
  socket_manager1_->addConnectionSocket(node_id, cluster_id, createMockSocket(1203), ping_interval,
                                        false /* rebalanced */, "tenant-a");
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), tenant_a_node), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager2_.get(), tenant_a_node), 1);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), tenant_b_node), 1);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));

  ASSERT_NE(socket_manager2_->getConnectionSocket(tenant_a_node), nullptr);
  EXPECT_FALSE(hasNodeConnCount(socket_manager2_.get(), tenant_a_node));
  socket_manager1_->markSocketDead(1201);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), tenant_a_node));
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), tenant_b_node), 1);

  socket_manager1_->markSocketDead(1202);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), tenant_b_node));
}

// --- Start-time map lifecycle tests ---

TEST_F(TestUpstreamSocketManager, StartTimeMapPopulatedOnAdd) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);

  EXPECT_TRUE(verifyFDToStartTimeMap(123));
  EXPECT_EQ(getFDToStartTimeMapSize(), 1);
}

TEST_F(TestUpstreamSocketManager, StartTimeMapCleanedOnGetConnectionSocket) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  EXPECT_EQ(getFDToStartTimeMapSize(), 1);

  auto retrieved = socket_manager_->getConnectionSocket(node_id);
  EXPECT_NE(retrieved, nullptr);
  EXPECT_EQ(getFDToStartTimeMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, StartTimeMapCleanedOnMarkIdleSocketDead) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  EXPECT_EQ(getFDToStartTimeMapSize(), 1);

  socket_manager_->markSocketDead(123);
  EXPECT_EQ(getFDToStartTimeMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, StartTimeMapMultipleSocketsTrackedIndependently) {
  auto socket1 = createMockSocket(100, "127.0.0.1:8080", "127.0.0.1:9090");
  auto socket2 = createMockSocket(200, "127.0.0.1:8081", "127.0.0.1:9091");
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket("node1", "cluster1", std::move(socket1), ping_interval);
  socket_manager_->addConnectionSocket("node2", "cluster2", std::move(socket2), ping_interval);

  EXPECT_EQ(getFDToStartTimeMapSize(), 2);
  EXPECT_TRUE(verifyFDToStartTimeMap(100));
  EXPECT_TRUE(verifyFDToStartTimeMap(200));

  socket_manager_->getConnectionSocket("node1");
  EXPECT_EQ(getFDToStartTimeMapSize(), 1);
  EXPECT_FALSE(verifyFDToStartTimeMap(100));
  EXPECT_TRUE(verifyFDToStartTimeMap(200));
}

TEST_F(TestUpstreamSocketManager, UpgradeTimeHistogramRecordedOnGet) {
  setupTLSWithMockHistograms();

  auto socket = createMockSocket(123);
  const std::chrono::seconds ping_interval(30);
  socket_manager_->addConnectionSocket("node", "cluster", std::move(socket), ping_interval);

  EXPECT_CALL(mock_cx_upgrade_time_, recordValue(_));
  auto retrieved = socket_manager_->getConnectionSocket("node");
  EXPECT_NE(retrieved, nullptr);
}

TEST_F(TestUpstreamSocketManager, IdleExpireTimeHistogramRecordedOnMarkDead) {
  setupTLSWithMockHistograms();

  auto socket = createMockSocket(123);
  const std::chrono::seconds ping_interval(30);
  socket_manager_->addConnectionSocket("node", "cluster", std::move(socket), ping_interval);

  EXPECT_CALL(mock_cx_idle_expire_time_, recordValue(_));
  socket_manager_->markSocketDead(123);
}

TEST_F(TestUpstreamSocketManager, SendPingEmitsIdlePingSentEvent) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Expect tunnel_setup on add.
  EXPECT_CALL(*access_log, log(_, _)).Times(1).RetiresOnSaturation();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  auto& sockets = getSocketsForNode(node_id);
  auto* mock_io_handle =
      dynamic_cast<NiceMock<Network::MockIoHandle>*>(&sockets.front()->ioHandle());

  EXPECT_CALL(*mock_io_handle, write(_))
      .WillRepeatedly([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        uint64_t len = buffer.length();
        buffer.drain(len);
        return Api::IoCallUint64Result{len, Api::IoError::none()};
      });

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::TcpUpstreamConnected);
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventIdlePingSent)),
                        IsStructString("socket_state", std::string(kLifecycleSocketStateIdle)))));
      });

  socket_manager_->sendPingForConnection(123);
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, PingAckEmitsIdlePingAckEvent) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Expect tunnel_setup on add.
  EXPECT_CALL(*access_log, log(_, _)).Times(1).RetiresOnSaturation();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  const std::string ping_response = "RPING";
  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce([&](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add(ping_response);
        return Api::IoCallUint64Result{ping_response.size(), Api::IoError::none()};
      });

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::TcpUpstreamConnected);
        EXPECT_THAT(metadata.fields(),
                    Contains(IsStructString("event", std::string(kLifecycleEventIdlePingAck))));
      });

  socket_manager_->onPingResponse(*mock_io_handle);
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, PingMissEmitsIdlePingMissEvent) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Expect tunnel_setup on add.
  EXPECT_CALL(*access_log, log(_, _)).Times(1).RetiresOnSaturation();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Default miss threshold is 3. First timeout should emit idle_ping_miss.
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::TcpUpstreamConnected);
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventIdlePingMiss)),
                        IsStructString("miss_count", "1"))));
      });

  socket_manager_->onPingTimeout(123);
  EXPECT_TRUE(verifyFDToNodeMap(123)); // Should still be alive.
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, PingTimeoutEmitsIdlePingTimeoutEvent) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  // Expect tunnel_setup on add.
  EXPECT_CALL(*access_log, log(_, _)).Times(1).RetiresOnSaturation();
  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Miss twice (below threshold=3) -- expect idle_ping_miss events.
  EXPECT_CALL(*access_log, log(_, _))
      .Times(2)
      .WillRepeatedly([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_THAT(metadata.fields(),
                    Contains(IsStructString("event", std::string(kLifecycleEventIdlePingMiss))));
      })
      .RetiresOnSaturation();
  socket_manager_->onPingTimeout(123);
  socket_manager_->onPingTimeout(123);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Third miss exceeds threshold -- expect idle_ping_timeout then tunnel_closed.
  testing::InSequence seq;
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventIdlePingTimeout)),
                        IsStructString("miss_count", "3"))));
      });
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventTunnelClosed)),
                        IsStructString("close_reason",
                                       std::string(kLifecycleCloseReasonIdlePingTimeout)))));
      });

  socket_manager_->onPingTimeout(123);
  EXPECT_FALSE(verifyFDToNodeMap(123)); // Should be dead.
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, DestructorEmitsDeferredCloseLogs) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 555;
  auto socket = createMockSocket(fd);

  // Expect tunnel_setup on add, then socket_handoff on get.
  EXPECT_CALL(*access_log, log(_, _)).Times(2).RetiresOnSaturation();
  socket_manager_->addConnectionSocket("node-x", "cluster-x", std::move(socket),
                                       std::chrono::seconds(30), false, "tenant-x");
  auto handed_off = socket_manager_->getConnectionSocket("node-x");
  ASSERT_NE(handed_off, nullptr);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Attach the lifecycle filter flag so markSocketDead defers the close log.
  socket_manager_->markUpstreamLifecycleFilterAttached(fd);

  // markSocketDead with empty close reason + filter attached = deferred.
  // This should NOT emit the close log yet.
  EXPECT_CALL(*access_log, log(_, _)).Times(0);
  socket_manager_->markSocketDead(fd);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Destructor should emit the deferred tunnel_closed log.
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata = lifecycleMetadata(stream_info);
        EXPECT_THAT(
            metadata.fields(),
            IsSupersetOf(StructMatchers(
                IsStructString("event", std::string(kLifecycleEventTunnelClosed)),
                IsStructString("close_reason", std::string(kLifecycleCloseReasonExplicitClose)))));
      });

  socket_manager_.reset(); // Triggers destructor.
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, DestructorSkipsDeferredCloseLogsWhenThreadLocalShutdown) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 555;
  auto socket = createMockSocket(fd);

  // Expect tunnel_setup on add, then socket_handoff on get.
  EXPECT_CALL(*access_log, log(_, _)).Times(2).RetiresOnSaturation();
  socket_manager_->addConnectionSocket("node-x", "cluster-x", std::move(socket),
                                       std::chrono::seconds(30), false, "tenant-x");
  auto handed_off = socket_manager_->getConnectionSocket("node-x");
  ASSERT_NE(handed_off, nullptr);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  // Attach the lifecycle filter flag so markSocketDead defers the close log.
  socket_manager_->markUpstreamLifecycleFilterAttached(fd);

  // markSocketDead with empty close reason + filter attached = deferred.
  // This should NOT emit the close log yet.
  EXPECT_CALL(*access_log, log(_, _)).Times(0);
  socket_manager_->markSocketDead(fd);
  testing::Mock::VerifyAndClearExpectations(access_log.get());

  thread_local_.shutdownGlobalThreading();

  // Destructor should skip emitting the deferred tunnel_closed log when thread-local is shutdown.
  EXPECT_CALL(*access_log, log(_, _)).Times(0);

  socket_manager_.reset(); // Triggers destructor.
  extension_->setTestOnlyAccessLogs({});
}

TEST_F(TestUpstreamSocketManager, OnPingResponseRearmsEmulatedEdgeReadEvent) {
  auto* file_event = new NiceMock<Event::MockFileEvent>();
  EXPECT_CALL(dispatcher_, createFileEvent_(123, _, Event::PlatformDefaultTriggerType, _))
      .WillOnce(Return(file_event));

  auto socket = createMockSocket(123);
  socket_manager_->addConnectionSocket("test-node", "test-cluster", std::move(socket),
                                       std::chrono::seconds(30));

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  // Valid RPING, partial ping, and non-fatal invalid response all re-arm Read on emulated edge.
  EXPECT_CALL(*mock_io_handle, read(_, _))
      .WillOnce([](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add("RPING");
        return Api::IoCallUint64Result{5, Api::IoError::none()};
      })
      .WillOnce([](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add("RP");
        return Api::IoCallUint64Result{2, Api::IoError::none()};
      })
      .WillOnce([](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
        buffer.add("INVALID");
        return Api::IoCallUint64Result{7, Api::IoError::none()};
      })
      .WillOnce(Return(Api::IoCallUint64Result{0, Api::IoError::none()}));

  EXPECT_CALL(*file_event, registerEventIfEmulatedEdge(Event::FileReadyType::Read)).Times(3);

  socket_manager_->onPingResponse(*mock_io_handle);
  socket_manager_->onPingResponse(*mock_io_handle);
  socket_manager_->onPingResponse(*mock_io_handle);
  // Graceful close tears down the socket without re-arming.
  socket_manager_->onPingResponse(*mock_io_handle);
  EXPECT_FALSE(verifyFDToNodeMap(123));
}

TEST_F(TestUpstreamSocketManager, OnPingResponseStopsRearmingWhenMissThresholdMarksSocketDead) {
  auto* file_event = new NiceMock<Event::MockFileEvent>();
  EXPECT_CALL(dispatcher_, createFileEvent_(123, _, Event::PlatformDefaultTriggerType, _))
      .WillOnce(Return(file_event));

  auto socket = createMockSocket(123);
  socket_manager_->addConnectionSocket("test-node", "test-cluster", std::move(socket),
                                       std::chrono::seconds(30));

  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(Return(123));

  // Default miss_threshold_ is 3: the first two invalid payloads re-arm Read, while the third
  // triggers markSocketDead (erasing fd_to_event_map_[123]) so rearm_read_event is a safe no-op.
  EXPECT_CALL(*mock_io_handle, read(_, _))
      .Times(3)
      .WillRepeatedly(
          [](Buffer::Instance& buffer, std::optional<uint64_t>) -> Api::IoCallUint64Result {
            buffer.add("WRONG");
            return Api::IoCallUint64Result{5, Api::IoError::none()};
          });

  EXPECT_CALL(*file_event, registerEventIfEmulatedEdge(Event::FileReadyType::Read)).Times(2);

  socket_manager_->onPingResponse(*mock_io_handle);
  EXPECT_TRUE(verifyFDToEventMap(123));
  socket_manager_->onPingResponse(*mock_io_handle);
  EXPECT_TRUE(verifyFDToEventMap(123));
  socket_manager_->onPingResponse(*mock_io_handle);
  EXPECT_FALSE(verifyFDToEventMap(123));
  EXPECT_FALSE(verifyFDToNodeMap(123));
}

TEST_F(TestUpstreamSocketManager, IdleCloseCountsReadError) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  expectIdleCloses({});

  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(123));
  EXPECT_CALL(io_handle, read(_, _))
      .WillOnce(Return(Api::IoCallUint64Result{0, Network::IoSocketError::create(ECONNRESET)}));
  socket_manager_->onPingResponse(io_handle);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleReadError), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleReadError)));
}

TEST_F(TestUpstreamSocketManager, IdleCloseCountsPeerClose) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));

  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(123));
  EXPECT_CALL(io_handle, read(_, _))
      .WillOnce(Return(Api::IoCallUint64Result{0, Api::IoError::none()}));
  socket_manager_->onPingResponse(io_handle);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdlePeerClose), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdlePeerClose)));
}

TEST_F(TestUpstreamSocketManager, IdleCloseCountsPingWriteFailure) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("test-node"), write(_)).WillOnce([](Buffer::Instance& buffer) {
    buffer.drain(buffer.length());
    return Api::IoCallUint64Result{0, Network::IoSocketError::create(EPIPE)};
  });

  socket_manager_->sendPingForConnection(123);

  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdlePingWriteFailure), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdlePingWriteFailure)));
}

TEST_F(TestUpstreamSocketManager, IdlePingWriteAgainClosesNothing) {
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("test-node"), write(_))
      .WillOnce([](Buffer::Instance&) {
        return Api::IoCallUint64Result{0, Network::IoSocketError::getIoSocketEagainError()};
      })
      .WillRepeatedly([](Buffer::Instance& buffer) {
        const uint64_t length = buffer.length();
        buffer.drain(length);
        return Api::IoCallUint64Result{length, Api::IoError::none()};
      });

  socket_manager_->sendPingForConnection(123);

  EXPECT_TRUE(verifyFDToNodeMap(123));
  expectIdleCloses({});
}

TEST_F(TestUpstreamSocketManager, IdleCloseCountsPingTimeoutOnceAtThreshold) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));

  // The default threshold is three misses, so the first two close nothing.
  socket_manager_->onPingTimeout(123);
  socket_manager_->onPingTimeout(123);
  EXPECT_TRUE(verifyFDToNodeMap(123));
  expectIdleCloses({});

  socket_manager_->onPingTimeout(123);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdlePingTimeout), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdlePingTimeout)));
}

TEST_F(TestUpstreamSocketManager, IdleCloseCountsUnexpectedData) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));

  readOnIdleSocket(123, "WRONG");
  readOnIdleSocket(123, "WRONG");
  EXPECT_TRUE(verifyFDToNodeMap(123));
  expectIdleCloses({});

  readOnIdleSocket(123, "WRONG");
  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleUnexpectedData)));
  // Unexpected bytes are misses, so they emit the same miss and timeout events as unanswered pings.
  EXPECT_THAT(lifecycle_events_, ElementsAre(std::string(kLifecycleEventTunnelSetup),
                                             std::string(kLifecycleEventIdlePingMiss),
                                             std::string(kLifecycleEventIdlePingMiss),
                                             std::string(kLifecycleEventIdlePingTimeout),
                                             std::string(kLifecycleEventTunnelClosed)));
}

TEST_F(TestUpstreamSocketManager, ShortIdleReadIsNoMiss) {
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  socket_manager_->setMissThreshold(1);

  readOnIdleSocket(123, "RP");

  EXPECT_TRUE(verifyFDToNodeMap(123));
  expectIdleCloses({});
}

// A read that is not RPING leaves an outstanding ping's response timer armed, so that timer can add
// a timeout miss after it. These sequences interleave onPingTimeout() the way that timer does.
TEST_F(TestUpstreamSocketManager, IdleCloseCountsUnexpectedDataAnywhereInTheMissRun) {
  recordLifecycleLogs();
  socket_manager_->addConnectionSocket("node-a", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-b", "test-cluster", createMockSocket(456),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-c", "test-cluster", createMockSocket(789),
                                       std::chrono::seconds(30));

  // The peer speaks twice before the outstanding ping's timer fires.
  readOnIdleSocket(123, "WRONG");
  readOnIdleSocket(123, "WRONG");
  socket_manager_->onPingTimeout(123);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1}});

  // One wrong answer, then only timeouts.
  readOnIdleSocket(456, "WRONG");
  socket_manager_->onPingTimeout(456);
  socket_manager_->onPingTimeout(456);
  EXPECT_FALSE(verifyFDToNodeMap(456));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 2}});

  // A timeout first, then a wrong answer in the middle of the run.
  socket_manager_->onPingTimeout(789);
  readOnIdleSocket(789, "WRONG");
  socket_manager_->onPingTimeout(789);
  EXPECT_FALSE(verifyFDToNodeMap(789));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 3}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleUnexpectedData),
                                          std::string(kLifecycleCloseReasonIdleUnexpectedData),
                                          std::string(kLifecycleCloseReasonIdleUnexpectedData)));
}

TEST_F(TestUpstreamSocketManager, WrongAnswerLeavesResponseTimerArmedForASecondMiss) {
  recordLifecycleLogs();
  // addConnectionSocket() creates the response timer and then the send timer, and the newest
  // expectation matches first, so the response timer is created second here.
  auto* send_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  auto* response_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  socket_manager_->addConnectionSocket("test-node", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("test-node"), write(_)).WillOnce([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });

  send_timer->invokeCallback();
  ASSERT_TRUE(response_timer->enabled_);
  readOnIdleSocket(123, "WRONG");
  EXPECT_TRUE(response_timer->enabled_);

  // The response timer fires for the ping the wrong answer did not answer, a second miss.
  response_timer->invokeCallback();
  EXPECT_TRUE(verifyFDToNodeMap(123));
  expectIdleCloses({});

  // So the third miss under the default threshold of three is the next wrong answer.
  readOnIdleSocket(123, "WRONG");
  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleUnexpectedData)));
}

TEST_F(TestUpstreamSocketManager, AnsweredPingClearsUnexpectedDataFromTheMissRun) {
  recordLifecycleLogs();
  socket_manager_->setMissThreshold(2);
  socket_manager_->addConnectionSocket("node-a", "test-cluster", createMockSocket(123),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-b", "test-cluster", createMockSocket(456),
                                       std::chrono::seconds(30));

  // At an even threshold, every ping answered with other bytes still closes as unexpected data.
  readOnIdleSocket(123, "WRONG");
  socket_manager_->onPingTimeout(123);
  EXPECT_FALSE(verifyFDToNodeMap(123));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1}});

  // An answered RPING ends the miss run, so the later timeouts name the reason.
  readOnIdleSocket(456, "WRONG");
  readOnIdleSocket(456, "RPING");
  socket_manager_->onPingTimeout(456);
  EXPECT_TRUE(verifyFDToNodeMap(456));
  socket_manager_->onPingTimeout(456);
  EXPECT_FALSE(verifyFDToNodeMap(456));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1},
                    {std::string(kLifecycleCloseReasonIdlePingTimeout), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleUnexpectedData),
                                          std::string(kLifecycleCloseReasonIdlePingTimeout)));
}

TEST_F(TestUpstreamSocketManager, CheckedOutTunnelCloseCountsUnderNoIdleCloseReason) {
  auto remote_closed = addActiveSocket("node-a", "test-cluster", 123);
  socket_manager_->setCloseReason(123, kLifecycleCloseReasonRemoteClose);
  socket_manager_->markSocketDead(123);

  auto ping_timed_out = addActiveSocket("node-b", "test-cluster", 456);
  socket_manager_->setCloseReason(456, StreamInfo::LocalCloseReasons::get().Http2PingTimeout);
  socket_manager_->markSocketDead(456);

  auto closed_without_reason = addActiveSocket("node-c", "test-cluster", 789);
  socket_manager_->markSocketDead(789);

  // Even a checked-out close that carries an idle reason is not an idle close.
  auto idle_reason = addActiveSocket("node-d", "test-cluster", 321);
  socket_manager_->setCloseReason(321, kLifecycleCloseReasonIdlePeerClose);
  socket_manager_->markSocketDead(321);

  for (const int fd : {123, 456, 789, 321}) {
    EXPECT_FALSE(verifyFDToNodeMap(fd)) << fd;
  }
  expectIdleCloses({});
}

TEST_F(TestUpstreamSocketManager, FindStartTimeReturnsNulloptIfNotFound) {
  EXPECT_EQ(findStartTime(123).has_value(), false);
}

TEST_F(TestUpstreamSocketManager, FindStartTimeReturnsValueIfFound) {
  auto socket = createMockSocket(123);
  const std::string node_id = "test-node";
  const std::string cluster_id = "test-cluster";
  const std::chrono::seconds ping_interval(30);

  socket_manager_->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval);
  EXPECT_EQ(findStartTime(123).has_value(), true);
  EXPECT_EQ(*findStartTime(123), MonotonicTime(std::chrono::milliseconds(1000)));
}

TEST_F(TestUpstreamSocketManager, SkipDetailedStatsSuppressesPerNodeGauges) {
  config_.set_enable_detailed_stats(true);
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());

  socket_manager_->addConnectionSocket("steady-node", "steady-cluster", createMockSocket(201),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/false);
  socket_manager_->addConnectionSocket("eph-node-1", "eph-node-1", createMockSocket(202),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/true);

  auto has_gauge = [&](const std::string& substr) {
    for (const auto& gauge : stats_store_.gauges()) {
      if (gauge->name().find(substr) != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  EXPECT_TRUE(has_gauge("steady-node"));
  EXPECT_TRUE(has_gauge("steady-cluster"));
  EXPECT_FALSE(has_gauge("eph-node-1"));

  // Closing the ephemeral socket still creates no detailed gauges.
  socket_manager_->markSocketDead(202);
  EXPECT_FALSE(has_gauge("eph-node-1"));
  socket_manager_->markSocketDead(201);
}

TEST_F(TestUpstreamSocketManager, SkipDetailedStatsCountsOnlyNormalSocketsOfANode) {
  config_.set_enable_detailed_stats(true);
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());
  const auto node_gauge = [&]() {
    return TestUtility::findGauge(stats_store_, "test_scope.test_prefix.nodes.mixed-node")->value();
  };

  socket_manager_->addConnectionSocket("mixed-node", "mixed-cluster", createMockSocket(401),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/true);
  socket_manager_->addConnectionSocket("mixed-node", "mixed-cluster", createMockSocket(402),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/false);
  socket_manager_->addConnectionSocket("mixed-node", "mixed-cluster", createMockSocket(403),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/true);
  EXPECT_EQ(node_gauge(), 1);

  // An idle skip socket closing leaves the normal socket's count.
  socket_manager_->markSocketDead(401);
  EXPECT_EQ(node_gauge(), 1);

  // A skip socket closing after a request took it also leaves it, here 402 is taken first.
  ASSERT_NE(socket_manager_->getConnectionSocket("mixed-node"), nullptr);
  ASSERT_NE(socket_manager_->getConnectionSocket("mixed-node"), nullptr);
  socket_manager_->markSocketDead(403);
  EXPECT_EQ(node_gauge(), 1);

  socket_manager_->markSocketDead(402);
  EXPECT_EQ(node_gauge(), 0);
}

// --- Onboarding tests ---

namespace {

// Stands in for a reverse connection cluster: runs connect_ where the pool's connect would run, and
// returns result_.
class FakeTunnelOnboarding : public TunnelOnboarding {
public:
  TunnelOnboardingResult onboardTunnel(const std::string& node_id) override {
    node_ids_.push_back(node_id);
    if (connect_) {
      connect_(node_id);
    }
    return result_;
  }

  std::function<void(const std::string&)> connect_;
  TunnelOnboardingResult result_{TunnelOnboardingResult::Onboarded};
  std::vector<std::string> node_ids_;
};

} // namespace

TEST_F(TestUpstreamSocketManager, OnboardingTakesTheSlottedSocketWhileAnOlderOneStaysParked) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(501),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(502),
                                       std::chrono::seconds(30));

  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    EXPECT_TRUE(socket_manager_->onboardingSlotArmed());
    taken = socket_manager_->takeOnboardingSocket(node_id);
    // A second connect in the same call finds the slot empty.
    EXPECT_EQ(socket_manager_->takeOnboardingSocket(node_id), nullptr);
  };
  EXPECT_EQ(socket_manager_->onboardSocket(502, onboarding), TunnelOnboardingResult::Onboarded);
  EXPECT_FALSE(socket_manager_->onboardingSlotArmed());
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));

  ASSERT_NE(taken, nullptr);
  EXPECT_EQ(taken->ioHandle().fdDoNotUse(), 502);
  EXPECT_FALSE(verifyFDToSocketItMap(502));
  EXPECT_FALSE(verifyFDToEventMap(502));
  EXPECT_FALSE(verifyFDToTimerMap(502));
  EXPECT_FALSE(verifyFDToPingSendTimerMap(502));
  // The onboarded socket stays tracked for its node until it closes.
  EXPECT_TRUE(verifyFDToNodeMap(502));
  EXPECT_EQ(getNodeToActiveFdCount("node-a"), 2);

  EXPECT_TRUE(verifyFDToSocketItMap(501));
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap("node-a"), 1);
  auto parked = socket_manager_->getConnectionSocket("node-a");
  ASSERT_NE(parked, nullptr);
  EXPECT_EQ(parked->ioHandle().fdDoNotUse(), 501);
}

TEST_F(TestUpstreamSocketManager, OnboardingHandsNoSocketToAnotherNodesHost) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(601),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-b", "cluster-a", createMockSocket(602),
                                       std::chrono::seconds(30));

  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string&) {
    EXPECT_EQ(socket_manager_->takeOnboardingSocket("node-b"), nullptr);
    // The refused take empties the slot too.
    EXPECT_EQ(socket_manager_->takeOnboardingSocket("node-a"), nullptr);
  };
  // The pool opened a connection, but it took no socket.
  EXPECT_EQ(socket_manager_->onboardSocket(601, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_TRUE(verifyFDToSocketItMap(601));
  EXPECT_TRUE(verifyFDToSocketItMap(602));
}

TEST_F(TestUpstreamSocketManager, OnboardingSlotEmptiedByACloseLeavesTheOlderSocketParked) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(701),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(702),
                                       std::chrono::seconds(30));

  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    socket_manager_->markSocketDead(702);
    EXPECT_TRUE(socket_manager_->onboardingSlotArmed());
    EXPECT_EQ(socket_manager_->takeOnboardingSocket(node_id), nullptr);
  };
  EXPECT_EQ(socket_manager_->onboardSocket(702, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_TRUE(verifyFDToSocketItMap(701));
  EXPECT_EQ(verifyAcceptedReverseConnectionsMap("node-a"), 1);
}

TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketThatIsNotParked) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(801),
                                       std::chrono::seconds(30));
  auto checked_out = socket_manager_->getConnectionSocket("node-a");
  ASSERT_NE(checked_out, nullptr);
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(802),
                                       std::chrono::seconds(30));
  socket_manager_->markSocketDraining(802);

  FakeTunnelOnboarding onboarding;
  for (const int fd : {801, 802, 803}) {
    EXPECT_EQ(socket_manager_->onboardSocket(fd, onboarding), TunnelOnboardingResult::NotParked)
        << fd;
  }
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());
  EXPECT_TRUE(verifyFDToSocketItMap(802));
}

// A response that arrives after the hand-off, split across reads, would reach the HTTP/2 codec.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketWhosePingAwaitsItsResponse) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(951),
                                       std::chrono::seconds(30));
  FakeTunnelOnboarding onboarding;
  setPingResponseTimer(951, true);
  EXPECT_EQ(socket_manager_->onboardSocket(951, onboarding), TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());
  EXPECT_TRUE(verifyFDToSocketItMap(951));

  // Once the ping is answered, the socket can be handed over.
  setPingResponseTimer(951, false);
  EXPECT_EQ(socket_manager_->onboardSocket(951, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// A ping that timed out below the miss threshold has no armed response timer, but its response
// can still arrive.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketWhosePingTimedOutUnanswered) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(955),
                                       std::chrono::seconds(30));
  FakeTunnelOnboarding onboarding;
  socket_manager_->onPingTimeout(955);
  ASSERT_TRUE(verifyFDToSocketItMap(955));
  setPingResponseTimer(955, false);
  EXPECT_EQ(socket_manager_->onboardSocket(955, onboarding), TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());
  EXPECT_TRUE(verifyFDToSocketItMap(955));

  // Once the response arrives, the socket can be handed over.
  readOnIdleSocket(955, "RPING");
  EXPECT_EQ(socket_manager_->onboardSocket(955, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// The late response to a ping that timed out arrives after the next ping went out, whose own
// response is still to come.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketWithAPingStillUnanswered) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(957),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  FakeTunnelOnboarding onboarding;
  socket_manager_->sendPingForConnection(957);
  socket_manager_->onPingTimeout(957);
  socket_manager_->sendPingForConnection(957);
  readOnIdleSocket(957, "RPING");
  EXPECT_EQ(socket_manager_->onboardSocket(957, onboarding), TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());

  readOnIdleSocket(957, "RPING");
  EXPECT_EQ(socket_manager_->onboardSocket(957, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// Two responses that arrive together raise one edge event, so one read takes both.
TEST_F(TestUpstreamSocketManager, OnboardingAcceptsASocketWhoseTwoResponsesArriveInOneRead) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(965),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  FakeTunnelOnboarding onboarding;
  socket_manager_->sendPingForConnection(965);
  socket_manager_->onPingTimeout(965);
  socket_manager_->sendPingForConnection(965);
  readOnIdleSocket(965, "RPINGRPING");
  EXPECT_EQ(socket_manager_->onboardSocket(965, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// A response split across reads completes on the read that brings its last byte.
TEST_F(TestUpstreamSocketManager, OnboardingAcceptsASocketWhoseResponseIsSplitAcrossReads) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(966),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  FakeTunnelOnboarding onboarding;
  socket_manager_->sendPingForConnection(966);
  readOnIdleSocket(966, "RPI");
  EXPECT_EQ(socket_manager_->onboardSocket(966, onboarding), TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());

  readOnIdleSocket(966, "NG");
  EXPECT_FALSE(verifyFDToPingMissesMap(966));
  EXPECT_EQ(socket_manager_->onboardSocket(966, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// A read asks for a fixed 16 KiB whatever the miss threshold, since answered pings clear misses
// and a socket can owe more responses than the threshold.
TEST_F(TestUpstreamSocketManager, PingReadAsksFor16KiBWhateverTheMissThreshold) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(970),
                                       std::chrono::seconds(30));
  std::vector<std::optional<uint64_t>> asked;
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(970));
  EXPECT_CALL(io_handle, read(_, _))
      .Times(2)
      .WillRepeatedly([&](Buffer::Instance& buffer, std::optional<uint64_t> max_length) {
        asked.push_back(max_length);
        buffer.add("RPING");
        return Api::IoCallUint64Result{5, Api::IoError::none()};
      });
  socket_manager_->setMissThreshold(1);
  socket_manager_->onPingResponse(io_handle);
  socket_manager_->setMissThreshold(100000);
  socket_manager_->onPingResponse(io_handle);
  EXPECT_THAT(asked, ElementsAre(std::optional<uint64_t>(16384), std::optional<uint64_t>(16384)));
}

// Unexpected bytes after a response keep the miss count, so a peer that pads every response is
// closed at the threshold.
TEST_F(TestUpstreamSocketManager, PaddedResponsesReachTheMissThreshold) {
  recordLifecycleLogs();
  socket_manager_->setMissThreshold(3);
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(973),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  for (int i = 0; i < 2; ++i) {
    socket_manager_->sendPingForConnection(973);
    readOnIdleSocket(973, "RPINGWRONG");
    EXPECT_TRUE(verifyFDToNodeMap(973)) << i;
  }
  socket_manager_->sendPingForConnection(973);
  readOnIdleSocket(973, "RPINGWRONG");
  EXPECT_FALSE(verifyFDToNodeMap(973));
  expectIdleCloses({{std::string(kLifecycleCloseReasonIdleUnexpectedData), 1}});
  EXPECT_THAT(close_reasons_, ElementsAre(std::string(kLifecycleCloseReasonIdleUnexpectedData)));
}

// A tail after whole responses waits for the rest of its response.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketWhoseReadEndsInsideTheNextResponse) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(971),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  FakeTunnelOnboarding onboarding;
  socket_manager_->sendPingForConnection(971);
  readOnIdleSocket(971, "RPINGRP");
  EXPECT_FALSE(verifyFDToUnansweredPingsMap(971));
  EXPECT_EQ(socket_manager_->onboardSocket(971, onboarding), TunnelOnboardingResult::NotParked);

  readOnIdleSocket(971, "ING");
  EXPECT_EQ(socket_manager_->onboardSocket(971, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// Whole responses before unexpected bytes still answer their pings, and the bytes are a miss.
TEST_F(TestUpstreamSocketManager, ResponsesBeforeUnexpectedBytesAnswerTheirPings) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(972),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  socket_manager_->sendPingForConnection(972);
  readOnIdleSocket(972, "RPINGWRONG");
  EXPECT_FALSE(verifyFDToUnansweredPingsMap(972));
  EXPECT_TRUE(verifyFDToPingMissesMap(972));
  EXPECT_TRUE(verifyFDToNodeMap(972));
}

// The rest of a partly read response would reach the pool's codec, even one no ping asked for.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketWithAPartlyReadResponse) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(969),
                                       std::chrono::seconds(30));
  FakeTunnelOnboarding onboarding;
  readOnIdleSocket(969, "RP");
  EXPECT_EQ(socket_manager_->onboardSocket(969, onboarding), TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());

  readOnIdleSocket(969, "ING");
  EXPECT_EQ(socket_manager_->onboardSocket(969, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// A partial response goes with its socket, so the next socket on the FD starts a fresh response.
TEST_F(TestUpstreamSocketManager, ClosedSocketsPartialResponseDoesNotJoinItsFdsNextSocket) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(967),
                                       std::chrono::seconds(30));
  readOnIdleSocket(967, "RPI");
  socket_manager_->markSocketDead(967);

  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(967),
                                       std::chrono::seconds(30));
  readOnIdleSocket(967, "NGRPI");
  EXPECT_TRUE(verifyFDToPingMissesMap(967));
}

// A checked out socket leaves its partial response behind too.
TEST_F(TestUpstreamSocketManager, CheckedOutSocketsPartialResponseDoesNotJoinItsFdsNextSocket) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(968),
                                       std::chrono::seconds(30));
  readOnIdleSocket(968, "RPI");
  ASSERT_NE(socket_manager_->getConnectionSocket("node-a"), nullptr);

  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(968),
                                       std::chrono::seconds(30));
  readOnIdleSocket(968, "NGRPI");
  EXPECT_TRUE(verifyFDToPingMissesMap(968));
}

// The hand-off removes the socket's read event and per-fd state, so a call from inside that
// event's read, before the read is done with them, is refused.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesACallFromInsideTheSocketsOwnReadEvent) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(959),
                                       std::chrono::seconds(30));
  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  socket_manager_->addConnectionSocket("node-b", "cluster-a", createMockSocket(960),
                                       std::chrono::seconds(30));
  FakeTunnelOnboarding other_onboarding;
  TunnelOnboardingResult inside = TunnelOnboardingResult::Onboarded;
  TunnelOnboardingResult other = TunnelOnboardingResult::NotEnabled;
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(io_handle, fdDoNotUse()).WillRepeatedly(Return(959));
  EXPECT_CALL(io_handle, read(_, _))
      .WillOnce([&](Buffer::Instance& buffer, std::optional<uint64_t>) {
        inside = socket_manager_->onboardSocket(959, onboarding);
        // Another socket's onboarding is not refused.
        other = socket_manager_->onboardSocket(960, other_onboarding);
        buffer.add("RPING");
        return Api::IoCallUint64Result{5, Api::IoError::none()};
      });
  socket_manager_->onPingResponse(io_handle);
  EXPECT_EQ(inside, TunnelOnboardingResult::NotParked);
  EXPECT_EQ(other, TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(other_onboarding.node_ids_, ElementsAre("node-b"));
  EXPECT_EQ(taken, nullptr);
  EXPECT_TRUE(verifyFDToSocketItMap(959));

  // Outside the read event, the same socket is handed over.
  EXPECT_EQ(socket_manager_->onboardSocket(959, onboarding), TunnelOnboardingResult::Onboarded);
  EXPECT_NE(taken, nullptr);
}

// Once the read is done with the socket's state, a hand-off is allowed. The re-arm stands in for
// a caller that hands the socket over there, since a real re-arm calls nothing back.
TEST_F(TestUpstreamSocketManager, OnboardingIsAllowedFromTheReadEventsFinalRearm) {
  auto* file_event = new NiceMock<Event::MockFileEvent>();
  EXPECT_CALL(dispatcher_, createFileEvent_(963, _, Event::PlatformDefaultTriggerType, _))
      .WillOnce(Return(file_event));
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(963),
                                       std::chrono::seconds(30));
  // No connect takes the socket here, so the event is not destroyed inside its own call.
  FakeTunnelOnboarding onboarding;
  TunnelOnboardingResult at_rearm = TunnelOnboardingResult::NotEnabled;
  EXPECT_CALL(*file_event, registerEventIfEmulatedEdge(Event::FileReadyType::Read))
      .WillOnce([&](uint32_t) { at_rearm = socket_manager_->onboardSocket(963, onboarding); });
  readOnIdleSocket(963, "RPING");
  EXPECT_EQ(at_rearm, TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

// A socket that closes with a ping unanswered leaves nothing that refuses a new socket on its FD.
TEST_F(TestUpstreamSocketManager, ClosedSocketsUnansweredPingDoesNotRefuseItsFdsNextSocket) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(958),
                                       std::chrono::seconds(30));
  EXPECT_CALL(idleIoHandle("node-a"), write(_)).WillRepeatedly([](Buffer::Instance& buffer) {
    const uint64_t length = buffer.length();
    buffer.drain(length);
    return Api::IoCallUint64Result{length, Api::IoError::none()};
  });
  socket_manager_->sendPingForConnection(958);
  socket_manager_->markSocketDead(958);

  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(958),
                                       std::chrono::seconds(30));
  FakeTunnelOnboarding onboarding;
  EXPECT_EQ(socket_manager_->onboardSocket(958, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_THAT(onboarding.node_ids_, ElementsAre("node-a"));
}

TEST_F(TestUpstreamSocketManager, OnboardingRefusesACallInsideAnother) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(961),
                                       std::chrono::seconds(30));
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(962),
                                       std::chrono::seconds(30));
  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding inner;
  FakeTunnelOnboarding outer;
  outer.connect_ = [&](const std::string& node_id) {
    EXPECT_EQ(socket_manager_->onboardSocket(962, inner), TunnelOnboardingResult::NotParked);
    // The refused inner call leaves the outer call's slot as it was.
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  EXPECT_EQ(socket_manager_->onboardSocket(961, outer), TunnelOnboardingResult::Onboarded);
  EXPECT_THAT(inner.node_ids_, testing::IsEmpty());
  ASSERT_NE(taken, nullptr);
  EXPECT_EQ(taken->ioHandle().fdDoNotUse(), 961);
  EXPECT_TRUE(verifyFDToSocketItMap(962));
}

TEST_F(TestUpstreamSocketManager, OnboardingRefusalLeavesTheSocketParked) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(901),
                                       std::chrono::seconds(30));

  FakeTunnelOnboarding onboarding;
  onboarding.result_ = TunnelOnboardingResult::Overflow;
  EXPECT_EQ(socket_manager_->onboardSocket(901, onboarding), TunnelOnboardingResult::Overflow);
  EXPECT_FALSE(socket_manager_->onboardingSlotArmed());
  EXPECT_TRUE(verifyFDToSocketItMap(901));
  EXPECT_TRUE(verifyFDToEventMap(901));
  EXPECT_TRUE(verifyFDToTimerMap(901));
  EXPECT_TRUE(verifyFDToPingSendTimerMap(901));
}

TEST_F(TestUpstreamSocketManager, OnboardingThatTookTheSocketAndReportsARefusalFailsItsConnect) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(911),
                                       std::chrono::seconds(30));

  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.result_ = TunnelOnboardingResult::Overflow;
  onboarding.connect_ = [&](const std::string& node_id) {
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  EXPECT_EQ(socket_manager_->onboardSocket(911, onboarding), TunnelOnboardingResult::ConnectFailed);
  EXPECT_NE(taken, nullptr);
}

TEST_F(TestUpstreamSocketManager, TakeOutsideOnboardingTakesNothing) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(921),
                                       std::chrono::seconds(30));
  EXPECT_FALSE(socket_manager_->onboardingSlotArmed());
  EXPECT_EQ(socket_manager_->takeOnboardingSocket("node-a"), nullptr);
  EXPECT_TRUE(verifyFDToSocketItMap(921));
}

TEST_F(TestUpstreamSocketManager, OnboardingRecordsNoUpgradeTime) {
  setupTLSWithMockHistograms();
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(931),
                                       std::chrono::seconds(30));

  EXPECT_CALL(mock_cx_upgrade_time_, recordValue(_)).Times(0);
  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  EXPECT_EQ(socket_manager_->onboardSocket(931, onboarding), TunnelOnboardingResult::Onboarded);
  EXPECT_NE(taken, nullptr);
  EXPECT_FALSE(verifyFDToStartTimeMap(931));
  EXPECT_FALSE(verifyFDToPingIntervalMap(931));
}

// The setup log runs before the socket's read event and send timer exist, so a call from it is
// refused.
TEST_F(TestUpstreamSocketManager, OnboardingRefusesASocketStillBeingRegistered) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});
  FakeTunnelOnboarding onboarding;
  TunnelOnboardingResult during_setup = TunnelOnboardingResult::Onboarded;
  bool called = false;
  // Only the setup log reads this body's locals, since TearDown() logs the close after they go.
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        EXPECT_EQ(lifecycleMetadata(stream_info).fields().at("event").string_value(),
                  kLifecycleEventTunnelSetup);
        called = true;
        during_setup = socket_manager_->onboardSocket(971, onboarding);
      })
      .WillRepeatedly(Return());
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(971),
                                       std::chrono::seconds(30));
  ASSERT_TRUE(called);
  EXPECT_EQ(during_setup, TunnelOnboardingResult::NotParked);
  EXPECT_THAT(onboarding.node_ids_, testing::IsEmpty());
  EXPECT_TRUE(verifyFDToSocketItMap(971));
  EXPECT_TRUE(verifyFDToEventMap(971));
}

TEST_F(TestUpstreamSocketManager, OnboardedTunnelLogsItsHandoffAndItsClose) {
  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const int fd = 941;
  // Built before the sequence, which would order the mock socket's own expectations too.
  Network::ConnectionSocketPtr socket = createMockSocket(fd);
  testing::InSequence sequence;
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        EXPECT_THAT(lifecycleMetadata(stream_info).fields(),
                    Contains(IsStructString("event", std::string(kLifecycleEventTunnelSetup))));
      });
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::UpstreamPoolReady);
        EXPECT_THAT(lifecycleMetadata(stream_info).fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructString("event", std::string(kLifecycleEventSocketHandoff)),
                        IsStructString("handoff_kind", std::string(kLifecycleHandoffKindOnboarded)),
                        IsStructString("socket_state", std::string(kLifecycleSocketStateHandedOff)),
                        IsStructNumber("fd", fd))));
      });
  // The lifecycle filter of the onboarded connection reports the close.
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context& context, const StreamInfo::StreamInfo& stream_info) {
        EXPECT_EQ(context.accessLogType(), AccessLog::AccessLogType::UpstreamEnd);
        EXPECT_THAT(
            lifecycleMetadata(stream_info).fields(),
            IsSupersetOf(StructMatchers(
                IsStructString("event", std::string(kLifecycleEventTunnelClosed)),
                IsStructString("close_reason", std::string(kLifecycleCloseReasonRemoteClose)),
                IsStructString("socket_state", std::string(kLifecycleSocketStateInUse)))));
      });

  socket_manager_->addConnectionSocket("node-a", "cluster-a", std::move(socket),
                                       std::chrono::seconds(30));
  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  ASSERT_EQ(socket_manager_->onboardSocket(fd, onboarding), TunnelOnboardingResult::Onboarded);

  socket_manager_->markUpstreamLifecycleFilterAttached(fd);
  socket_manager_->markSocketDead(fd);
  EXPECT_FALSE(verifyFDToNodeMap(fd));
  socket_manager_->maybeEmitDeferredCloseLog(fd, kLifecycleCloseReasonRemoteClose);
  EXPECT_EQ(socket_manager_->getLifecycleInfo(fd), nullptr);
}

TEST_F(TestUpstreamSocketManager, OnboardedSkipDetailedStatsSocketKeepsItsNodeGaugeUntouched) {
  config_.set_enable_detailed_stats(true);
  extension_ =
      std::make_unique<ReverseTunnelAcceptorExtension>(*socket_interface_, context_, config_);
  socket_manager_ = std::make_unique<UpstreamSocketManager>(dispatcher_, extension_.get());
  const auto node_gauge = [&]() {
    return TestUtility::findGauge(stats_store_, "test_scope.test_prefix.nodes.mixed-node")->value();
  };
  socket_manager_->addConnectionSocket("mixed-node", "mixed-cluster", createMockSocket(981),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/true);
  socket_manager_->addConnectionSocket("mixed-node", "mixed-cluster", createMockSocket(982),
                                       std::chrono::seconds(10), true, "", "", "", false,
                                       /*skip_detailed_stats=*/false);
  ASSERT_EQ(node_gauge(), 1);

  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& node_id) {
    taken = socket_manager_->takeOnboardingSocket(node_id);
  };
  ASSERT_EQ(socket_manager_->onboardSocket(981, onboarding), TunnelOnboardingResult::Onboarded);
  ASSERT_NE(taken, nullptr);

  // The onboarded skip socket's close leaves the normal socket's count.
  socket_manager_->markSocketDead(981);
  EXPECT_EQ(node_gauge(), 1);
  socket_manager_->markSocketDead(982);
  EXPECT_EQ(node_gauge(), 0);
}

TEST_F(TestUpstreamSocketManagerRebalancing, OnboardedSocketKeepsItsRebalanceCountUntilItCloses) {
  const std::string node_id = "test-node";
  socket_manager1_->addConnectionSocket(node_id, "test-cluster", createMockSocket(1401),
                                        std::chrono::seconds(30), false /* rebalanced */);
  socket_manager1_->addConnectionSocket(node_id, "test-cluster", createMockSocket(1402),
                                        std::chrono::seconds(30), true /* rebalanced */);
  ASSERT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);

  Network::ConnectionSocketPtr taken;
  FakeTunnelOnboarding onboarding;
  onboarding.connect_ = [&](const std::string& id) {
    taken = socket_manager1_->takeOnboardingSocket(id);
  };
  ASSERT_EQ(socket_manager1_->onboardSocket(1401, onboarding), TunnelOnboardingResult::Onboarded);
  ASSERT_NE(taken, nullptr);
  // A redial of the node still sees this worker hold the onboarded socket.
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);

  // A socket a request checked out and closed releases nothing.
  ASSERT_NE(socket_manager1_->getConnectionSocket(node_id), nullptr);
  socket_manager1_->markSocketDead(1402);
  EXPECT_EQ(getNodeConnCount(socket_manager1_.get(), node_id), 1);

  socket_manager1_->markSocketDead(1401);
  EXPECT_FALSE(hasNodeConnCount(socket_manager1_.get(), node_id));
}

TEST_F(TestUpstreamSocketManager, HandoffKeepsThePingInterval) {
  Event::PostCb posted_cb;
  EXPECT_CALL(dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) { posted_cb = std::move(cb); });

  setNodeConnCount(socket_manager_.get(), "handoff-node", 1);
  socket_manager_->handoffSocketToWorker("handoff-node", "handoff-cluster", createMockSocket(311),
                                         std::chrono::milliseconds(500));
  ASSERT_TRUE(posted_cb != nullptr);
  posted_cb();

  EXPECT_EQ(pingIntervalFor(311), std::chrono::milliseconds(500));
}

TEST_F(TestUpstreamSocketManager, PerConnectionPingIntervalHonoredAcrossDifferentFilters) {
  std::vector<NiceMock<Event::MockTimer>*> timers;
  std::vector<std::chrono::milliseconds> enabled_durations;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillRepeatedly([&](Event::TimerCb) {
    auto* timer = new NiceMock<Event::MockTimer>();
    ON_CALL(*timer, enableTimer(_, _))
        .WillByDefault([&](const std::chrono::milliseconds d, const ScopeTrackedObject*) {
          enabled_durations.push_back(d);
        });
    timers.push_back(timer);
    return timer;
  });

  // First socket uses a 2s ping interval; second uses 20s on the same worker.
  socket_manager_->addConnectionSocket("node-fast", "cluster-fast", createMockSocket(101),
                                       std::chrono::seconds(2));
  ASSERT_EQ(enabled_durations.size(), 1);
  EXPECT_GE(enabled_durations[0], std::chrono::milliseconds(2000));
  EXPECT_LE(enabled_durations[0], std::chrono::milliseconds(2300));

  socket_manager_->addConnectionSocket("node-slow", "cluster-slow", createMockSocket(102),
                                       std::chrono::seconds(20));
  ASSERT_EQ(enabled_durations.size(), 2);
  EXPECT_GE(enabled_durations[1], std::chrono::milliseconds(20000));
  EXPECT_LE(enabled_durations[1], std::chrono::milliseconds(23000));

  EXPECT_TRUE(verifyFDToPingIntervalMap(101));
  EXPECT_TRUE(verifyFDToPingIntervalMap(102));
  EXPECT_EQ(getFDToPingIntervalMapSize(), 2);

  // Sending pings arms each socket response timeout at half of its own ping interval.
  auto* io1 = dynamic_cast<NiceMock<Network::MockIoHandle>*>(
      &getSocketsForNode("node-fast").front()->ioHandle());
  auto* io2 = dynamic_cast<NiceMock<Network::MockIoHandle>*>(
      &getSocketsForNode("node-slow").front()->ioHandle());
  EXPECT_CALL(*io1, write(_)).WillOnce([](Buffer::Instance& b) {
    const uint64_t n = b.length();
    b.drain(n);
    return Api::IoCallUint64Result{n, Api::IoError::none()};
  });
  EXPECT_CALL(*io2, write(_)).WillOnce([](Buffer::Instance& b) {
    const uint64_t n = b.length();
    b.drain(n);
    return Api::IoCallUint64Result{n, Api::IoError::none()};
  });

  socket_manager_->sendPingForConnection(101);
  ASSERT_EQ(enabled_durations.size(), 3);
  EXPECT_EQ(enabled_durations[2], std::chrono::milliseconds(1000));

  socket_manager_->sendPingForConnection(102);
  ASSERT_EQ(enabled_durations.size(), 4);
  EXPECT_EQ(enabled_durations[3], std::chrono::milliseconds(10000));

  // Receiving RPING responses re-arms each send timer with its own interval.
  auto respond = [&](int fd) {
    auto mock_io = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*mock_io, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(*mock_io, read(_, _)).WillOnce([](Buffer::Instance& buf, std::optional<uint64_t>) {
      buf.add("RPING");
      return Api::IoCallUint64Result{5, Api::IoError::none()};
    });
    socket_manager_->onPingResponse(*mock_io);
  };

  respond(101);
  ASSERT_EQ(enabled_durations.size(), 5);
  EXPECT_GE(enabled_durations[4], std::chrono::milliseconds(2000));
  EXPECT_LE(enabled_durations[4], std::chrono::milliseconds(2300));

  respond(102);
  ASSERT_EQ(enabled_durations.size(), 6);
  EXPECT_GE(enabled_durations[5], std::chrono::milliseconds(20000));
  EXPECT_LE(enabled_durations[5], std::chrono::milliseconds(23000));

  // Cleanup on getConnectionSocket and markSocketDead removes the per-fd interval entry.
  EXPECT_NE(socket_manager_->getConnectionSocket("node-fast"), nullptr);
  EXPECT_FALSE(verifyFDToPingIntervalMap(101));
  EXPECT_TRUE(verifyFDToPingIntervalMap(102));

  socket_manager_->markSocketDead(102);
  EXPECT_FALSE(verifyFDToPingIntervalMap(102));
  EXPECT_EQ(getFDToPingIntervalMapSize(), 0);
}

TEST_F(TestUpstreamSocketManager, MissingPingIntervalIsABug) {
  socket_manager_->addConnectionSocket("node-a", "cluster-a", createMockSocket(211),
                                       std::chrono::seconds(1));
  socket_manager_->addConnectionSocket("node-b", "cluster-b", createMockSocket(212),
                                       std::chrono::seconds(1));
  erasePingInterval(211);
  erasePingInterval(212);

  EXPECT_ENVOY_BUG(socket_manager_->sendPingForConnection(211),
                   "reverse_tunnel: no ping interval for fd 211");
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  // Where ENVOY_BUG only logs, markSocketDead removed 211 from the idle pool.
  EXPECT_FALSE(verifyFDToSocketItMap(211));
  EXPECT_EQ(socket_manager_->getConnectionSocket("node-a"), nullptr);
#endif

  auto mock_io = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io, fdDoNotUse()).WillRepeatedly(Return(212));
  // The read happens in the death test's child process in debug builds.
  ON_CALL(*mock_io, read(_, _)).WillByDefault([](Buffer::Instance& buf, std::optional<uint64_t>) {
    buf.add("RPING");
    return Api::IoCallUint64Result{5, Api::IoError::none()};
  });
  EXPECT_ENVOY_BUG(socket_manager_->onPingResponse(*mock_io),
                   "reverse_tunnel: no ping interval for fd 212");
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  // Where ENVOY_BUG only logs, markSocketDead removed 212 from the idle pool.
  EXPECT_FALSE(verifyFDToSocketItMap(212));
  EXPECT_EQ(socket_manager_->getConnectionSocket("node-b"), nullptr);
#endif
}

TEST_F(TestUpstreamSocketManager, ShortAndSubSecondPingIntervalsPreserveMillisecondTimeouts) {
  std::vector<std::chrono::milliseconds> enabled_durations;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillRepeatedly([&](Event::TimerCb) {
    auto* timer = new NiceMock<Event::MockTimer>();
    ON_CALL(*timer, enableTimer(_, _))
        .WillByDefault([&](const std::chrono::milliseconds d, const ScopeTrackedObject*) {
          enabled_durations.push_back(d);
        });
    return timer;
  });

  // 500ms sub-second interval and 1s interval must not truncate to 0ms timeouts.
  socket_manager_->addConnectionSocket("node-500ms", "cluster-a", createMockSocket(201),
                                       std::chrono::milliseconds(500));
  ASSERT_EQ(enabled_durations.size(), 1);
  EXPECT_GE(enabled_durations[0], std::chrono::milliseconds(500));
  EXPECT_LE(enabled_durations[0], std::chrono::milliseconds(575));

  socket_manager_->addConnectionSocket("node-1s", "cluster-b", createMockSocket(202),
                                       std::chrono::seconds(1));
  ASSERT_EQ(enabled_durations.size(), 2);
  EXPECT_GE(enabled_durations[1], std::chrono::milliseconds(1000));
  EXPECT_LE(enabled_durations[1], std::chrono::milliseconds(1150));

  auto* io1 = dynamic_cast<NiceMock<Network::MockIoHandle>*>(
      &getSocketsForNode("node-500ms").front()->ioHandle());
  auto* io2 = dynamic_cast<NiceMock<Network::MockIoHandle>*>(
      &getSocketsForNode("node-1s").front()->ioHandle());
  EXPECT_CALL(*io1, write(_)).WillOnce([](Buffer::Instance& b) {
    const uint64_t n = b.length();
    b.drain(n);
    return Api::IoCallUint64Result{n, Api::IoError::none()};
  });
  EXPECT_CALL(*io2, write(_)).WillOnce([](Buffer::Instance& b) {
    const uint64_t n = b.length();
    b.drain(n);
    return Api::IoCallUint64Result{n, Api::IoError::none()};
  });

  socket_manager_->sendPingForConnection(201);
  ASSERT_EQ(enabled_durations.size(), 3);
  EXPECT_EQ(enabled_durations[2], std::chrono::milliseconds(250));

  socket_manager_->sendPingForConnection(202);
  ASSERT_EQ(enabled_durations.size(), 4);
  EXPECT_EQ(enabled_durations[3], std::chrono::milliseconds(500));
}

} // namespace ReverseConnection.
} // namespace Bootstrap.
} // namespace Extensions.
} // namespace Envoy.
