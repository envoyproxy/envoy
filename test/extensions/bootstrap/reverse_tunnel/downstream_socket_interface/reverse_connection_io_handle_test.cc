#include <sys/socket.h>
#include <unistd.h>

#include <utility>
#include <vector>

#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/address_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/downstream_reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_initiator.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/common/tls/mock_ssl_handshaker.h"
#include "test/mocks/access_log/mocks.h"
#include "test/mocks/api/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "openssl/ssl.h"

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

using testing::Contains;
using testing::Key;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

using TransportSockets::Tls::MockSslHandshakerImpl;

// Fully-qualified name of the setup-latency histogram: the fixture's scope prefix followed by the
// stat prefix configured on the extension.
constexpr char kTunnelSetupTimeHistogram[] = "test_scope.reverse_connections.tunnel_setup_time";

// ReverseConnectionIOHandle Test Class.

class ReverseConnectionIOHandleTest : public Event::TestUsingSimulatedTime, public testing::Test {
protected:
  std::unique_ptr<TestScopedStaticReloadableFeaturesRuntime> listener_drain_runtime_;

  void setListenerDrainGuard(bool enabled) {
    listener_drain_runtime_.reset();
    listener_drain_runtime_ = std::make_unique<TestScopedStaticReloadableFeaturesRuntime>(
        std::vector<std::pair<std::string, bool>>{{"reverse_tunnel_listener_drain", enabled}});
  }

  ReverseConnectionIOHandleTest() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));

    // Make the jittered reconnect backoff deterministic in tests. The backoff is the deterministic
    // exponential schedule (1s, 2s, 4s, ...) plus addJitter()'s upward jitter of random() % (15% of
    // the interval). With a fixed random of 3999 the jitter is reproducible, e.g. the first three
    // failures yield 1099/2099/4399ms (1000+99, 2000+99, 4000+399).
    ON_CALL(context_.api_.random_, random()).WillByDefault(Return(3999));

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelInitiator>();

    // Set stat prefix to "reverse_connections" for tests.
    config_.set_stat_prefix("reverse_connections");
    // Enable detailed stats for tests that need per-node/cluster stats.
    config_.set_enable_detailed_stats(true);

    // Create the extension.
    extension_ = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);

    // Set up mock dispatcher with default expectations.
    EXPECT_CALL(dispatcher_, createTimer_(_))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
    EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());

    // Keep getSocket() ReturnRef targets stable across multiple setupMockConnection() calls.
    held_sockets_.reserve(16);
  }

  void TearDown() override {
    io_handle_.reset();
    while (!dispatcher_.to_delete_.empty()) {
      dispatcher_.to_delete_.pop_front();
    }
    held_sockets_.clear();
    extension_.reset();
    socket_interface_.reset();
    while (!dispatcher_.to_delete_.empty()) {
      dispatcher_.to_delete_.pop_front();
    }
  }

  // Helper to create a ReverseConnectionIOHandle with specified configuration.
  std::unique_ptr<ReverseConnectionIOHandle>
  createTestIOHandle(const ReverseConnectionSocketConfig& config,
                     ReverseTunnelInitiatorExtension* extension_override = nullptr) {
    // Create a test socket file descriptor.
    const os_fd_t test_fd =
        Api::OsSysCallsSingleton::get().socket(AF_INET, SOCK_STREAM, 0).return_value_;
    EXPECT_TRUE(SOCKET_VALID(test_fd));

    // Create the IO handle.
    ReverseTunnelInitiatorExtension* extension_ptr =
        extension_override != nullptr ? extension_override : extension_.get();
    return std::make_unique<ReverseConnectionIOHandle>(test_fd, config, cluster_manager_,
                                                       *extension_ptr, *stats_scope_);
  }

  // Helper to create a default test configuration.
  ReverseConnectionSocketConfig createDefaultTestConfig() {
    ReverseConnectionSocketConfig config;
    config.src_cluster_id = "test-cluster";
    config.src_node_id = "test-node";
    config.enable_circuit_breaker = true;
    config.remote_clusters.push_back(RemoteClusterConnectionConfig("remote-cluster", 2));
    // The extension always supplies this in production; mirror that here.
    config.handshake_configurator = std::make_shared<Http1HandshakeConfigurator>();
    return config;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  // TestStore (rather than IsolatedStoreImpl) so tests can read back recorded histogram samples.
  Stats::TestUtil::TestStore stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};

  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelInitiator> socket_interface_;
  std::unique_ptr<ReverseTunnelInitiatorExtension> extension_;
  std::unique_ptr<ReverseConnectionIOHandle> io_handle_;

  // Mock cluster manager.
  NiceMock<Upstream::MockClusterManager> cluster_manager_;

  // Thread local components for testing.
  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> thread_local_registry_;
  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> another_tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> another_thread_local_registry_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  // Mock sockets for testing. Each setupMockConnection() appends one so multiple queued
  // connections can keep live getSocket() references. Reserve capacity so push_back never
  // reallocates and invalidates ReturnRef()/Invoke bindings to earlier elements.
  std::vector<std::unique_ptr<Network::ConnectionSocket>> held_sockets_;
  std::unique_ptr<Network::ConnectionSocket> mock_socket_; // legacy alias for last socket

  // Thread Local Setup Helpers.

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

  // Multi-Thread Local Setup Helpers.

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

  // Connection Management Helpers.

  bool listenerWantRead() const { return io_handle_->listener_want_read_; }

  bool isReverseConnStarted() const { return io_handle_->is_reverse_conn_started_; }

  void maybePushConn() { io_handle_->maybePushConn(); }

  void addConnectionToEstablishedQueue(Network::ClientConnectionPtr connection,
                                       Buffer::InstancePtr residual_bytes = nullptr,
                                       std::string reverse_connection_id = "test-conn-id") {
    io_handle_->established_connections_.push(
        {std::move(reverse_connection_id), std::move(connection), std::move(residual_bytes)});
  }

  void initiateOneReverseConnection(const std::string& cluster_name,
                                    const std::string& host_address,
                                    Upstream::HostConstSharedPtr host) {
    io_handle_->initiateOneReverseConnection(cluster_name, host_address, host);
  }

  void maintainReverseConnections() { io_handle_->maintainReverseConnections(); }

  void maintainClusterConnections(const std::string& cluster_name,
                                  const RemoteClusterConnectionConfig& cluster_config) {
    io_handle_->maintainClusterConnections(cluster_name, cluster_config);
  }

  // Host Management Helpers.

  void maybeUpdateHostsMappingsAndConnections(const std::string& cluster_id,
                                              const std::vector<std::string>& hosts,
                                              uint32_t reverse_connection_count = 1) {
    RemoteClusterConnectionConfig cluster_config(cluster_id, reverse_connection_count);
    io_handle_->maybeUpdateHostsMappingsAndConnections(cluster_id, hosts, cluster_config);
  }

  bool shouldAttemptConnectionToHost(const std::string& host_address,
                                     const std::string& cluster_name,
                                     uint32_t reverse_connection_count = 1) {
    RemoteClusterConnectionConfig cluster_config(cluster_name, reverse_connection_count);
    return io_handle_->shouldAttemptConnectionToHost(host_address, cluster_name, cluster_config);
  }

  void trackConnectionFailure(const std::string& host_address, const std::string& cluster_name) {
    io_handle_->trackConnectionFailure(host_address, cluster_name);
  }

  void trackConnectionFailureWithRetryAfter(const std::string& host_address,
                                            const std::string& cluster_name,
                                            std::chrono::milliseconds retry_after) {
    io_handle_->trackConnectionFailure(host_address, cluster_name, retry_after);
  }

  // Returns the backoff window (backoff_until - last_failure_time) in ms for a host. Both stamps
  // come from the same trackConnectionFailure() call, so this is the exact delay, free of
  // wall-clock drift.
  int64_t getBackoffDelayMs(const std::string& host_address) const {
    const auto& info = getHostConnectionInfo(host_address);
    return std::chrono::duration_cast<std::chrono::milliseconds>(info.backoff_until -
                                                                 info.last_failure_time)
        .count();
  }

  void resetHostBackoff(const std::string& host_address) {
    io_handle_->resetHostBackoff(host_address);
  }

  // Data Access Helpers.

  const absl::flat_hash_map<std::string, ReverseConnectionIOHandle::HostConnectionInfo>&
  getHostToConnInfoMap() const {
    return io_handle_->host_to_conn_info_map_;
  }

  const ReverseConnectionIOHandle::HostConnectionInfo&
  getHostConnectionInfo(const std::string& host_address) const {
    auto it = io_handle_->host_to_conn_info_map_.find(host_address);
    EXPECT_NE(it, io_handle_->host_to_conn_info_map_.end())
        << "Host " << host_address << " not found in host_to_conn_info_map_";
    return it->second;
  }

  ReverseConnectionIOHandle::HostConnectionInfo&
  getMutableHostConnectionInfo(const std::string& host_address) {
    auto it = io_handle_->host_to_conn_info_map_.find(host_address);
    EXPECT_NE(it, io_handle_->host_to_conn_info_map_.end())
        << "Host " << host_address << " not found in host_to_conn_info_map_";
    return it->second;
  }

  const std::vector<std::unique_ptr<RCConnectionWrapper>>& getConnectionWrappers() const {
    return io_handle_->connection_wrappers_;
  }

  const absl::flat_hash_map<RCConnectionWrapper*, std::string>& getConnWrapperToHostMap() const {
    return io_handle_->conn_wrapper_to_host_map_;
  }

  // Test Data Setup Helpers.

  void addHostConnectionInfo(const std::string& host_address, const std::string& cluster_name,
                             uint32_t target_count) {
    io_handle_->host_to_conn_info_map_.emplace(
        host_address, ReverseConnectionIOHandle::HostConnectionInfo(host_address, cluster_name,
                                                                    target_count, dispatcher_));
  }

  std::vector<uint64_t> setupTimeSamples() {
    if (!stats_store_.histogramRecordedValues(kTunnelSetupTimeHistogram)) {
      return {};
    }
    return stats_store_.histogramValues(kTunnelSetupTimeHistogram, /*clear=*/false);
  }

  // Helper to create a mock host.
  Upstream::HostConstSharedPtr createMockHost(const std::string& address) {
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
    auto mock_address = std::make_shared<Network::Address::Ipv4Instance>(address, 8080);
    EXPECT_CALL(*mock_host, address()).WillRepeatedly(Return(mock_address));
    return mock_host;
  }

  // Helper to create a mock host with a pipe address (no IP/port).
  Upstream::HostConstSharedPtr createMockPipeHost(const std::string& path) {
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
    auto status_or_pipe = Network::Address::PipeInstance::create(path);
    auto owned = std::move(status_or_pipe.value());
    std::shared_ptr<Network::Address::PipeInstance> shared_pipe(std::move(owned));
    Network::Address::InstanceConstSharedPtr mock_address = shared_pipe;
    EXPECT_CALL(*mock_host, address()).WillRepeatedly(Return(mock_address));
    return mock_host;
  }

  std::unique_ptr<NiceMock<Network::MockClientConnection>> getDeletableConn() {
    auto mock_connection = std::make_unique<NiceMock<Network::MockClientConnection>>();
    EXPECT_CALL(*mock_connection, dispatcher()).WillRepeatedly(ReturnRef(dispatcher_));
    // shutdown() calls getSocket() before close(); the mock has no default for a reference return.
    static Network::ConnectionSocketPtr empty_socket;
    EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(empty_socket));

    return mock_connection;
  }

  // Helper method to set up mock connection with proper socket expectations.
  std::unique_ptr<NiceMock<Network::MockClientConnection>> setupMockConnection() {
    auto mock_connection = getDeletableConn();

    // Create a mock socket for the connection.
    auto mock_socket_ptr = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();

    // Set up IO handle expectations.
    EXPECT_CALL(*mock_io_handle, resetFileEvents()).WillRepeatedly(Return());
    EXPECT_CALL(*mock_io_handle, isOpen()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_io_handle, duplicate()).WillRepeatedly([]() {
      auto duplicated_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
      EXPECT_CALL(*duplicated_handle, isOpen()).WillRepeatedly(Return(true));
      return duplicated_handle;
    });

    // Set up socket expectations.
    EXPECT_CALL(*mock_socket_ptr, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
    EXPECT_CALL(*mock_socket_ptr, isOpen()).WillRepeatedly(Return(true));

    // Store the mock_io_handle in the socket before casting.
    mock_socket_ptr->io_handle_ = std::move(mock_io_handle);

    // Cast the mock to the base ConnectionSocket type and keep it alive for getSocket().
    held_sockets_.push_back(std::unique_ptr<Network::ConnectionSocket>(mock_socket_ptr.release()));
    mock_socket_ = nullptr;
    const size_t socket_index = held_sockets_.size() - 1;

    // Set up connection expectations for getSocket(). Index-based Invoke stays valid even if the
    // vector reallocates (unlike ReturnRef(held_sockets_.back())).
    EXPECT_CALL(*mock_connection, getSocket())
        .WillRepeatedly([this, socket_index]() -> Network::ConnectionSocketPtr& {
          return held_sockets_[socket_index];
        });

    return mock_connection;
  }

  // Helper to access private members for testing.
  void addWrapperToHostMap(RCConnectionWrapper* wrapper, const std::string& host_address) {
    io_handle_->conn_wrapper_to_host_map_[wrapper] = host_address;
  }

  // Transfer ownership of a wrapper into the io handle so onConnectionDone() can find and remove
  // it.
  void pushConnectionWrapper(std::unique_ptr<RCConnectionWrapper> wrapper) {
    io_handle_->connection_wrappers_.push_back(std::move(wrapper));
  }

  void cleanup() { io_handle_->cleanup(); }

  void emitAccessLog(const std::string& event, const std::string& host_address,
                     const std::string& cluster_name, const std::string& connection_key,
                     const std::string& error_message) {
    io_handle_->emitAccessLog(event, host_address, cluster_name, connection_key, 0, error_message);
  }

  Event::Dispatcher& getThreadLocalDispatcher() const {
    return io_handle_->getThreadLocalDispatcher();
  }

  bool isThreadLocalDispatcherAvailable() const {
    return io_handle_->isThreadLocalDispatcherAvailable();
  }

  TimeSource& getTimeSource() const { return io_handle_->getTimeSource(); }

  void removeStaleHostAndCloseConnections(const std::string& host) {
    io_handle_->removeStaleHostAndCloseConnections(host);
  }

  // Helper to get the established connections queue size (if accessible)
  size_t getEstablishedConnectionsSize() const {
    return io_handle_->established_connections_.size();
  }
};

// Test getClusterManager returns correct reference.
TEST_F(ReverseConnectionIOHandleTest, GetClusterManager) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Verify that getClusterManager returns the correct reference.
  EXPECT_EQ(&io_handle_->getClusterManager(), &cluster_manager_);
}

// Basic setup.
TEST_F(ReverseConnectionIOHandleTest, BasicSetup) {
  // Test that constructor doesn't crash and creates a valid instance.
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Verify the IO handle has a valid file descriptor.
  EXPECT_TRUE(SOCKET_VALID(io_handle_->fdDoNotUse()));
}

// listen() is a no-op for the initiator
TEST_F(ReverseConnectionIOHandleTest, ListenNoOp) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Test that listen() returns success (0) with no error.
  auto result = io_handle_->listen(10);
  EXPECT_EQ(result.return_value_, 0);
  EXPECT_EQ(result.errno_, 0);
}

// initializeFileEvent arms a zero-mask file event and records listener read intent.
TEST_F(ReverseConnectionIOHandleTest, InitializeFileEventArmsZeroMaskAndWantsRead) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);
  EXPECT_FALSE(listenerWantRead());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  EXPECT_TRUE(listenerWantRead());
  // FD stays the original socket; wakeups are synthetic events, not kernel events.
  EXPECT_GE(io_handle_->fdDoNotUse(), 0);
}

// Listener swap path: resetFileEvents then re-initialize without restarting maintenance.
TEST_F(ReverseConnectionIOHandleTest, InitializeFileEventAfterResetSkipsMaintenanceRestart) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(isReverseConnStarted());
  const int fd_before = io_handle_->fdDoNotUse();

  // Mimic ~TcpListenerImpl then a new TcpListenerImpl on the same socket.
  io_handle_->resetFileEvents();
  EXPECT_FALSE(listenerWantRead());

  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());
  EXPECT_TRUE(isReverseConnStarted());
  EXPECT_EQ(fd_before, io_handle_->fdDoNotUse());
}

// Test that we do NOT update stats for the cluster if src_node_id is empty.
TEST_F(ReverseConnectionIOHandleTest, EmptySrcNodeIdNoStatsUpdate) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Create config with empty src_node_id.
  ReverseConnectionSocketConfig empty_node_config;
  empty_node_config.src_cluster_id = "test-cluster";
  empty_node_config.src_node_id = ""; // Empty node ID
  empty_node_config.remote_clusters.push_back(RemoteClusterConnectionConfig("remote-cluster", 2));

  io_handle_ = createTestIOHandle(empty_node_config);
  EXPECT_NE(io_handle_, nullptr);

  // Call maintainReverseConnections - should return early due to empty src_node_id.
  maintainReverseConnections();

  // Verify that no stats were updated.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map.size(), 0); // No stats should be created
}

// Test that rev_conn_retry_timer_ gets created and enabled upon calling initializeFileEvent.
TEST_F(ReverseConnectionIOHandleTest, RetryTimerEnabled) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Mock timer expectations.
  auto mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _));

  // Mock file event callback.
  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };

  // Call initializeFileEvent - this should create and enable the retry timer.
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
}

// Test that rev_conn_retry_timer_ is properly managed when reverse connection is started.
TEST_F(ReverseConnectionIOHandleTest, RetryTimerWhenReverseConnStarted) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Mock timer expectations.
  auto mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _));

  // Mock file event callback.
  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };

  // Call initializeFileEvent to create the timer.
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  // Listener swap: reset then re-init. Maintenance must not restart (timer already exists).
  io_handle_->resetFileEvents();
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
}

// Test that we do not initiate reverse tunnels when thread local cluster is not present.
TEST_F(ReverseConnectionIOHandleTest, NoThreadLocalClusterCannotConnect) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up cluster manager to return nullptr for non-existent cluster.
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("non-existent-cluster"))
      .WillOnce(Return(nullptr));

  // Call maintainClusterConnections with non-existent cluster.
  RemoteClusterConnectionConfig cluster_config("non-existent-cluster", 2);
  maintainClusterConnections("non-existent-cluster", cluster_config);

  // Verify that CannotConnect gauge was updated for the cluster.
  auto stat_map = extension_->getCrossWorkerStatMap();

  for (const auto& stat : stat_map) {
    std::cout << stat.first << " " << stat.second << std::endl;
  }
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.non-existent-cluster.cannot_connect"],
            1);
}

// Test that we do not initiate reverse tunnels when cluster has no hosts.
TEST_F(ReverseConnectionIOHandleTest, NoHostsInClusterCannotConnect) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster with empty host map.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("empty-cluster"))
      .WillOnce(Return(mock_thread_local_cluster.get()));

  // Set up empty priority set.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Set up empty cross priority host map.
  auto empty_host_map = std::make_shared<Upstream::HostMap>();
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(empty_host_map)));

  // Call maintainClusterConnections with empty cluster.
  RemoteClusterConnectionConfig cluster_config("empty-cluster", 2);
  maintainClusterConnections("empty-cluster", cluster_config);

  // Verify that CannotConnect gauge was updated for the cluster.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.empty-cluster.cannot_connect"], 1);
}

// Test that a connection count of 0 returns before the cluster lookup, so idle ticks are not
// reported as failed connection attempts.
TEST_F(ReverseConnectionIOHandleTest, ZeroConnectionCountSkipsClusterLookup) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);

  RemoteClusterConnectionConfig cluster_config("idle-cluster", 0);
  maintainClusterConnections("idle-cluster", cluster_config);
}

// Test maybeUpdateHostsMappingsAndConnections with valid hosts.
TEST_F(ReverseConnectionIOHandleTest, MaybeUpdateHostsMappingsValidHosts) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with some hosts.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host1 = createMockHost("192.168.1.1");
  auto mock_host2 = createMockHost("192.168.1.2");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host1);
  (*host_map)["192.168.1.2"] = std::const_pointer_cast<Upstream::Host>(mock_host2);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Call maintainClusterConnections which will create HostConnectionInfo entries and call.
  // maybeUpdateHostsMappingsAndConnections
  RemoteClusterConnectionConfig cluster_config("test-cluster", 2);
  maintainClusterConnections("test-cluster", cluster_config);

  // Verify that hosts were added to the mapping.
  const auto& host_to_conn_info_map = getHostToConnInfoMap();
  EXPECT_THAT(host_to_conn_info_map, UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.2")));
}

// Test maybeUpdateHostsMappingsAndConnections with no new hosts.
TEST_F(ReverseConnectionIOHandleTest, MaybeUpdateHostsMappingsNoNewHosts) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with multiple hosts.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host1 = createMockHost("192.168.1.1");
  auto mock_host2 = createMockHost("192.168.1.2");
  auto mock_host3 = createMockHost("192.168.1.3");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host1);
  (*host_map)["192.168.1.2"] = std::const_pointer_cast<Upstream::Host>(mock_host2);
  (*host_map)["192.168.1.3"] = std::const_pointer_cast<Upstream::Host>(mock_host3);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Call maintainClusterConnections which will create HostConnectionInfo entries and call.
  // maybeUpdateHostsMappingsAndConnections
  RemoteClusterConnectionConfig cluster_config("test-cluster", 2);
  maintainClusterConnections("test-cluster", cluster_config);

  // Verify that all three host entries exist after maintainClusterConnections.
  const auto& host_to_conn_info_map = getHostToConnInfoMap();
  EXPECT_THAT(host_to_conn_info_map,
              UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.2"), Key("192.168.1.3")));

  // Now test partial host removal by calling maybeUpdateHostsMappingsAndConnections with fewer.
  // hosts
  std::vector<std::string> reduced_host_addresses = {"192.168.1.1", "192.168.1.3"};
  maybeUpdateHostsMappingsAndConnections("test-cluster", reduced_host_addresses);

  // Verify that the removed host was cleaned up but others remain.
  const auto& updated_host_to_conn_info_map = getHostToConnInfoMap();
  EXPECT_THAT(updated_host_to_conn_info_map,
              UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.3")));
}

// Test shouldAttemptConnectionToHost with valid host and no existing connections.
TEST_F(ReverseConnectionIOHandleTest, ShouldAttemptConnectionToHostValidHost) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Populate the host entry directly. A dial-based setup would install backoff on the null tcpConn
  // and defeat the fresh-host assertion below. cluster_config is reused for the disabled handle.
  RemoteClusterConnectionConfig cluster_config("test-cluster", 2);
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  // Test with valid host and no existing connections.
  bool should_attempt = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_TRUE(should_attempt);

  // Test circuit breaker disabled scenario - should always return true regardless of backoff state.
  // First, put the host in backoff by tracking a failure.
  trackConnectionFailure("192.168.1.1", "test-cluster");

  // Verify host is in backoff with circuit breaker enabled (default).
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));

  // Now create a new IO handle with circuit breaker disabled.
  auto config_disabled = createDefaultTestConfig();
  config_disabled.enable_circuit_breaker = false;
  auto io_handle_disabled = createTestIOHandle(config_disabled);
  EXPECT_NE(io_handle_disabled, nullptr);

  // Set up the same thread local cluster for the new IO handle.
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Call maintainClusterConnections to create HostConnectionInfo entries in the new IO handle.
  maintainClusterConnections("test-cluster", cluster_config);

  // Put the host in backoff in the new IO handle.
  io_handle_disabled->trackConnectionFailure("192.168.1.1", "test-cluster");

  // With circuit breaker disabled, shouldAttemptConnectionToHost should always return true.
  EXPECT_TRUE(io_handle_disabled->shouldAttemptConnectionToHost("192.168.1.1", "test-cluster",
                                                                cluster_config));
}

// Test trackConnectionFailure puts host in backoff.
TEST_F(ReverseConnectionIOHandleTest, TrackConnectionFailurePutsHostInBackoff) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Populate the host entry directly. A dial-based setup would install backoff on the null tcpConn
  // and defeat the fresh-host assertion below.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  // Verify host is initially not in backoff.
  bool should_attempt_before = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_TRUE(should_attempt_before);

  // Call trackConnectionFailure to put host in backoff.
  trackConnectionFailure("192.168.1.1", "test-cluster");

  // Verify host is now in backoff.
  bool should_attempt_after = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_FALSE(should_attempt_after);

  // Verify stat gauges - should show backoff state.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.backoff"], 1);

  // Test that trackConnectionFailure returns if host_to_conn_info_map_ does not have an entry.
  // Call trackConnectionFailure with a host that doesn't exist in host_to_conn_info_map_
  trackConnectionFailure("non-existent-host", "test-cluster");

  // Verify that no stats were updated since the host doesn't exist.
  auto stat_map_after_non_existent = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(
      stat_map_after_non_existent["test_scope.reverse_connections.host.non-existent-host.backoff"],
      0);

  // maintainClusterConnections skips hosts in backoff, so the backed-off host is not re-dialed.
  maintainClusterConnections("test-cluster", RemoteClusterConnectionConfig("test-cluster", 2));

  // Verify that the host is still in backoff state.
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));
}

// Test resetHostBackoff resets the backoff.
TEST_F(ReverseConnectionIOHandleTest, ResetHostBackoff) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Populate the host entry directly. A dial-based setup would install backoff on the null tcpConn
  // and defeat the fresh-host assertion below.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  // Verify host is initially not in backoff.
  bool should_attempt_before = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_TRUE(should_attempt_before);

  // Call trackConnectionFailure to put host in backoff.
  trackConnectionFailure("192.168.1.1", "test-cluster");

  // Verify host is now in backoff.
  bool should_attempt_after_failure = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_FALSE(should_attempt_after_failure);

  // Verify stat gauges - should show backoff state.
  auto stat_map_after_failure = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map_after_failure["test_scope.reverse_connections.host.192.168.1.1.backoff"], 1);

  // Call resetHostBackoff to reset the backoff.
  resetHostBackoff("192.168.1.1");

  // Verify host is no longer in backoff.
  bool should_attempt_after_reset = shouldAttemptConnectionToHost("192.168.1.1", "test-cluster");
  EXPECT_TRUE(should_attempt_after_reset);

  // Verify stat gauges - should show recovered state.
  auto stat_map_after_reset = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map_after_reset["test_scope.reverse_connections.host.192.168.1.1.backoff"], 0);
  EXPECT_EQ(stat_map_after_reset["test_scope.reverse_connections.host.192.168.1.1.recovered"], 1);
}

// Test resetHostBackoff returns if host_to_conn_info_map_ does not have an entry.
TEST_F(ReverseConnectionIOHandleTest, ResetHostBackoffReturnsIfHostNotFound) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Call resetHostBackoff with a host that doesn't exist in host_to_conn_info_map_
  // This should not crash and should return early.
  resetHostBackoff("non-existent-host");

  // Verify that no stats were updated since the host doesn't exist.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.non-existent-host.recovered"], 0);
}

// Test trackConnectionFailure deterministic exponential backoff with upward jitter. The schedule is
// base * 2^(failure_count-1) (1s, 2s, 4s, ...) plus addJitter()'s random() % (15% of the interval).
// With the fixture's fixed random of 3999 the jitter is exactly 1000+99/2000+99/4000+399ms.
TEST_F(ReverseConnectionIOHandleTest, TrackConnectionFailureExponentialBackoff) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Populate the host entry directly. A dial-based setup would install backoff on the null tcpConn
  // and start the exponential schedule from a non-zero failure count.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  // Get initial host info.
  const auto& host_info_initial = getHostConnectionInfo("192.168.1.1");
  EXPECT_EQ(host_info_initial.failure_count, 0);

  // getBackoffDelayMs() measures backoff_until - last_failure_time, the exact delay free of
  // wall-clock slop, so the deterministic+jitter values can be asserted precisely.
  // Failure 1: 1000 (base) + 3999 % 150  = 1000 + 99  = 1099ms.
  trackConnectionFailure("192.168.1.1", "test-cluster");
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 1);
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 1099);

  // Failure 2: 2000 + 3999 % 300 = 2000 + 99 = 2099ms.
  trackConnectionFailure("192.168.1.1", "test-cluster");
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 2);
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 2099);

  // Failure 3: 4000 + 3999 % 600 = 4000 + 399 = 4399ms.
  trackConnectionFailure("192.168.1.1", "test-cluster");
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 3);
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 4399);

  // Verify that shouldAttemptConnectionToHost returns false during backoff.
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));
}

// Test that a server Retry-After hint is honored as the per-host backoff: bounded by the configured
// max (default 30s) and then jittered upward like every other reconnect delay.
TEST_F(ReverseConnectionIOHandleTest, TrackConnectionFailureHonorsRetryAfter) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // A 7s hint is below the cap, so it is used as-is then jittered: 7000 + 3999 % 1050 = 7000 + 849.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);
  trackConnectionFailureWithRetryAfter("192.168.1.1", "test-cluster",
                                       std::chrono::milliseconds(7000));
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 7849);
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));

  // A 20-minute hint is first clamped to the 30s max, then jittered: 30000 + 3999 % 4500 = 33999.
  // (Jitter is intentionally applied after the cap and not re-capped, so a small overshoot is
  // expected.)
  addHostConnectionInfo("192.168.1.2", "test-cluster", 1);
  trackConnectionFailureWithRetryAfter("192.168.1.2", "test-cluster",
                                       std::chrono::milliseconds(1200000));
  EXPECT_EQ(getBackoffDelayMs("192.168.1.2"), 33999);
}

// A hint below one second is ignored, so the computed backoff applies; one second or more is
// honored.
TEST_F(ReverseConnectionIOHandleTest, TrackConnectionFailureIgnoresSubSecondRetryAfter) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // First failure with no usable hint: 1000 (base) + 3999 % 150 = 1099ms.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);
  trackConnectionFailureWithRetryAfter("192.168.1.1", "test-cluster",
                                       std::chrono::milliseconds(500));
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 1099);

  addHostConnectionInfo("192.168.1.2", "test-cluster", 1);
  trackConnectionFailureWithRetryAfter("192.168.1.2", "test-cluster", std::chrono::milliseconds(0));
  EXPECT_EQ(getBackoffDelayMs("192.168.1.2"), 1099);

  // A 2s hint is honored: 2000 + 3999 % 300 = 2099ms.
  addHostConnectionInfo("192.168.1.3", "test-cluster", 1);
  trackConnectionFailureWithRetryAfter("192.168.1.3", "test-cluster",
                                       std::chrono::milliseconds(2000));
  EXPECT_EQ(getBackoffDelayMs("192.168.1.3"), 2099);
}

// Test that max_reconnect_backoff caps the exponential schedule. With a 5s cap, the schedule
// saturates at 5000ms (then jittered) instead of continuing to 8s/16s/etc.
TEST_F(ReverseConnectionIOHandleTest, TrackConnectionFailureRespectsConfiguredMaxBackoff) {
  // Rebuild the extension with a 5s max_reconnect_backoff, then wire its thread-local slot (the IO
  // handle reads the time source through the extension's slot, so it must be set on this instance).
  config_.mutable_max_reconnect_backoff()->set_seconds(5);
  extension_ = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);
  setupThreadLocalSlot();
  EXPECT_EQ(extension_->maxReconnectBackoffMs(), 5000);

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config); // Uses the rebuilt extension_.
  ASSERT_NE(io_handle_, nullptr);

  // Drive 4 failures. The deterministic step on the 4th failure would be 1000 * 2^3 = 8000ms, but
  // it is capped at the configured 5000ms and then jittered: 5000 + 3999 % 750 = 5000 + 249 =
  // 5249ms.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);
  for (int i = 0; i < 4; ++i) {
    trackConnectionFailure("192.168.1.1", "test-cluster");
  }
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 4);
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 5249);
}

// Test that resetHostBackoff clears failure_count so the next failure restarts at the base
// interval.
TEST_F(ReverseConnectionIOHandleTest, ResetHostBackoffRestartsScheduleAtBase) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // Escalate (failure_count starts at 0), then reset.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);
  trackConnectionFailure("192.168.1.1", "test-cluster"); // failure_count 0 -> 1
  trackConnectionFailure("192.168.1.1", "test-cluster"); // failure_count 1 -> 2
  trackConnectionFailure("192.168.1.1", "test-cluster"); // failure_count 2 -> 3
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 3);
  resetHostBackoff("192.168.1.1");
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 0);

  // The next failure starts from the base interval again (1000 + jitter), not an escalated value.
  trackConnectionFailure("192.168.1.1", "test-cluster");
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").failure_count, 1);
  EXPECT_EQ(getBackoffDelayMs("192.168.1.1"), 1099);
}

// Test host mapping and backoff integration.
TEST_F(ReverseConnectionIOHandleTest, HostMappingAndBackoffIntegration) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster for cluster-A.
  auto mock_thread_local_cluster_a = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("cluster-A"))
      .WillRepeatedly(Return(mock_thread_local_cluster_a.get()));

  // Set up priority set with hosts for cluster-A.
  auto mock_priority_set_a = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster_a, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set_a));

  // Create host map for cluster-A with hosts A1, A2, A3.
  auto host_map_a = std::make_shared<Upstream::HostMap>();
  auto mock_host_a1 = createMockHost("192.168.1.1");
  auto mock_host_a2 = createMockHost("192.168.1.2");
  auto mock_host_a3 = createMockHost("192.168.1.3");
  (*host_map_a)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host_a1);
  (*host_map_a)["192.168.1.2"] = std::const_pointer_cast<Upstream::Host>(mock_host_a2);
  (*host_map_a)["192.168.1.3"] = std::const_pointer_cast<Upstream::Host>(mock_host_a3);

  EXPECT_CALL(*mock_priority_set_a, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map_a)));

  // Set up mock thread local cluster for cluster-B.
  auto mock_thread_local_cluster_b = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("cluster-B"))
      .WillRepeatedly(Return(mock_thread_local_cluster_b.get()));

  // Set up priority set with hosts for cluster-B.
  auto mock_priority_set_b = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster_b, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set_b));

  // Create host map for cluster-B with hosts B1, B2.
  auto host_map_b = std::make_shared<Upstream::HostMap>();
  auto mock_host_b1 = createMockHost("192.168.2.1");
  auto mock_host_b2 = createMockHost("192.168.2.2");
  (*host_map_b)["192.168.2.1"] = std::const_pointer_cast<Upstream::Host>(mock_host_b1);
  (*host_map_b)["192.168.2.2"] = std::const_pointer_cast<Upstream::Host>(mock_host_b2);

  EXPECT_CALL(*mock_priority_set_b, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map_b)));

  // Steps 1 and 2 create initial host mappings directly without dialing. A dial-based setup would
  // install backoff on the null tcpConn and defeat the normal-host assertions below.
  maybeUpdateHostsMappingsAndConnections("cluster-A",
                                         {"192.168.1.1", "192.168.1.2", "192.168.1.3"});
  maybeUpdateHostsMappingsAndConnections("cluster-B", {"192.168.2.1", "192.168.2.2"});

  // Verify all hosts exist initially.
  const auto& host_to_conn_info_map_initial = getHostToConnInfoMap();
  EXPECT_THAT(host_to_conn_info_map_initial,
              UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.2"), Key("192.168.1.3"),
                                   Key("192.168.2.1"), Key("192.168.2.2")));

  // Step 3: Put some hosts in backoff.
  trackConnectionFailure("192.168.1.1", "cluster-A"); // 192.168.1.1 in backoff
  trackConnectionFailure("192.168.2.1", "cluster-B"); // 192.168.2.1 in backoff
  // 192.168.1.2, 192.168.1.3, 192.168.2.2 remain normal

  // Verify backoff states.
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "cluster-A")); // In backoff
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.2.1", "cluster-B")); // In backoff
  EXPECT_TRUE(shouldAttemptConnectionToHost("192.168.1.2", "cluster-A"));  // Normal
  EXPECT_TRUE(shouldAttemptConnectionToHost("192.168.1.3", "cluster-A"));  // Normal
  EXPECT_TRUE(shouldAttemptConnectionToHost("192.168.2.2", "cluster-B"));  // Normal

  // Step 4: Update host mappings.
  // - Move 192.168.1.2 from cluster-A to cluster-B
  // - Remove 192.168.1.3 from cluster-A
  // - Add new host 192.168.1.4 to cluster-A
  maybeUpdateHostsMappingsAndConnections(
      "cluster-A", {"192.168.1.1", "192.168.1.4"}); // 192.168.1.2, 192.168.1.3 removed
  maybeUpdateHostsMappingsAndConnections(
      "cluster-B", {"192.168.2.1", "192.168.2.2", "192.168.1.2"}); // 192.168.1.2 added

  // Step 5: Verify backoff states are preserved for existing hosts.
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "cluster-A")); // Still in backoff
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.2.1", "cluster-B")); // Still in backoff

  // Step 6: Verify moved host has clean state.
  EXPECT_TRUE(shouldAttemptConnectionToHost("192.168.1.2", "cluster-B")); // Moved, no backoff

  // Step 7: Verify removed host is cleaned up.
  const auto& host_to_conn_info_map_after = getHostToConnInfoMap();
  EXPECT_EQ(host_to_conn_info_map_after.find("192.168.1.3"),
            host_to_conn_info_map_after.end()); // Removed

  // Step 8: Verify stats are updated correctly.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.backoff"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.2.1.backoff"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.2.backoff"],
            0); // Reset when moved
}

// Test initiateOneReverseConnection when connection establishment fails.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionFailure) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // First call maintainClusterConnections to create HostConnectionInfo entries.
  RemoteClusterConnectionConfig cluster_config("test-cluster", 2);
  maintainClusterConnections("test-cluster", cluster_config);

  // Mock tcpConn to return null connection (simulating connection failure)
  Upstream::MockHost::MockCreateConnectionData failed_conn_data;
  failed_conn_data.connection_ = nullptr; // Connection creation failed
  failed_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(failed_conn_data));

  // Call initiateOneReverseConnection - should fail.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  EXPECT_TRUE(getConnectionWrappers().empty());

  // Verify that CannotConnect stats are set.
  // Calculation: 3 increments total.
  // - 2 increments from maintainClusterConnections (target_connection_count = 2)
  // - 1 increment from our direct call to initiateOneReverseConnection
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.cannot_connect"], 3);
}

// Test initiateOneReverseConnection when connection establishment is successful.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionSuccess) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entry using helper method.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Set up mock for successful connection.
  auto mock_connection = getDeletableConn();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection - should succeed.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify that Connecting stats are set.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"], 1);

  // Verify that connection wrapper is added to the map.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);
}

// Test that reverse connection initiation works with custom stat scope.
TEST_F(ReverseConnectionIOHandleTest, InitiateReverseConnectionWithCustomScope) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Create config with custom stat prefix.
  ReverseConnectionSocketConfig custom_prefix_config;
  custom_prefix_config.src_cluster_id = "test-cluster";
  custom_prefix_config.src_node_id = "test-node";
  custom_prefix_config.remote_clusters.push_back(RemoteClusterConnectionConfig("test-cluster", 1));

  // Create a new extension with custom stat prefix.
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface custom_config;
  custom_config.set_stat_prefix("custom_stats");
  custom_config.set_enable_detailed_stats(true);

  auto custom_extension =
      std::make_unique<ReverseTunnelInitiatorExtension>(context_, custom_config);
  custom_extension->setTestOnlyTLSRegistry(std::move(tls_slot_));
  custom_prefix_config.handshake_configurator = custom_extension->handshakeConfigurator();

  // Replace the class member io_handle_ with our custom one for this test
  auto original_io_handle = std::move(io_handle_);
  io_handle_ = std::make_unique<ReverseConnectionIOHandle>(-1, // dummy fd
                                                           custom_prefix_config, cluster_manager_,
                                                           *custom_extension, *stats_scope_);

  // Initialize the file event to set up worker_dispatcher_ properly.
  Event::FileReadyCb mock_callback = [](uint32_t) { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entry using helper method.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Set up mock for successful connection.
  auto mock_connection = getDeletableConn();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection using the helper method - should succeed.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify that Connecting stats are set with custom stat prefix.
  auto stat_map = custom_extension->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.custom_stats.host.192.168.1.1.connecting"], 1);

  // Restore the original io_handle_
  io_handle_ = std::move(original_io_handle);
}

// Test maintainClusterConnections skips hosts that already have enough connections.
TEST_F(ReverseConnectionIOHandleTest, MaintainClusterConnectionsSkipsHostsWithEnoughConnections) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // First call maintainClusterConnections to create HostConnectionInfo entries.
  RemoteClusterConnectionConfig cluster_config("test-cluster", 1); // Only need 1 connection
  maintainClusterConnections("test-cluster", cluster_config);

  // Manually add a connection key to simulate having enough connections.
  const auto& host_info = getHostConnectionInfo("192.168.1.1");
  EXPECT_EQ(host_info.connection_keys.size(), 0); // Initially no connections

  // Manually add a connection key to the host info to simulate having enough connections.
  auto& mutable_host_info = getMutableHostConnectionInfo("192.168.1.1");
  mutable_host_info.connection_keys.insert("fake-connection-key");

  // Verify we now have enough connections.
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 1);

  // Call maintainClusterConnections again - should skip the host since it has enough connections.
  maintainClusterConnections("test-cluster", cluster_config);

  // Verify that no additional connection attempts were made.
  // The host should still have exactly 1 connection.
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 1);
}

// Test initiateOneReverseConnection with empty host address.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionEmptyHostAddress) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Call initiateOneReverseConnection with empty host address - should fail.
  initiateOneReverseConnection("test-cluster", "", nullptr);
  EXPECT_TRUE(getConnectionWrappers().empty());

  // When host address is empty, only cluster stats are updated.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.cannot_connect"], 1);
}

// Test initiateOneReverseConnection with non-existent cluster.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionNonExistentCluster) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up cluster manager to return nullptr for non-existent cluster.
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("non-existent-cluster"))
      .WillOnce(Return(nullptr));

  // Call initiateOneReverseConnection with non-existent cluster - should fail.
  initiateOneReverseConnection("non-existent-cluster", "192.168.1.1", nullptr);

  // When cluster is not found, both host and cluster stats are updated.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.cannot_connect"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.non-existent-cluster.cannot_connect"],
            1);

  // No wrapper should be created since the cluster doesn't exist.
  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 0);
}

// Null cluster info records CannotConnect without crashing.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionNullClusterInfo) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  EXPECT_CALL(*mock_thread_local_cluster, info()).WillRepeatedly(Return(nullptr));

  auto mock_host = createMockHost("192.168.1.1");
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  EXPECT_TRUE(getConnectionWrappers().empty());

  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.cannot_connect"], 1);
}

// Test mixed success and failure scenarios for multiple connection attempts.
TEST_F(ReverseConnectionIOHandleTest, InitiateMultipleConnectionsMixedResults) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with hosts.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host1 = createMockHost("192.168.1.1");
  auto mock_host2 = createMockHost("192.168.1.2");
  auto mock_host3 = createMockHost("192.168.1.3");

  // MockHostDescription already has a cluster_ member that's returned by cluster().
  // We don't need to set up expectations for it.
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host1);
  (*host_map)["192.168.1.2"] = std::const_pointer_cast<Upstream::Host>(mock_host2);
  (*host_map)["192.168.1.3"] = std::const_pointer_cast<Upstream::Host>(mock_host3);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entries for all hosts with target count of 3.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1); // Host 1
  addHostConnectionInfo("192.168.1.2", "test-cluster", 1); // Host 2
  addHostConnectionInfo("192.168.1.3", "test-cluster", 1); // Host 3

  // Set up connection outcomes in sequence:
  // 1. First host: successful connection
  // 2. Second host: null connection (failure)
  // 3. Third host: successful connection

  // Prepare mock connections that will be transferred to the wrappers.
  auto mock_connection1 = getDeletableConn();
  auto mock_connection3 = getDeletableConn();

  // Set up connection info for the connections.
  auto local_address = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.2", 40000);
  auto remote_address1 = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto remote_address3 = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.3", 8080);

  // Set up local/remote addresses for connections using the stream_info_.
  mock_connection1->stream_info_.downstream_connection_info_provider_->setLocalAddress(
      local_address);
  mock_connection1->stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      remote_address1);

  mock_connection3->stream_info_.downstream_connection_info_provider_->setLocalAddress(
      local_address);
  mock_connection3->stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      remote_address3);

  // Set up expectations on the mock connections before they're moved.
  // Set up connection expectations for mock_connection1.
  EXPECT_CALL(*mock_connection1, id()).WillRepeatedly(Return(1));
  EXPECT_CALL(*mock_connection1, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection1, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection1, connect());
  EXPECT_CALL(*mock_connection1, addReadFilter(_));
  EXPECT_CALL(*mock_connection1, write(_, _))
      .Times(1)
      .WillOnce([](Buffer::Instance& buffer, bool) -> void {
        // Drain the buffer to simulate actual write.
        buffer.drain(buffer.length());
      });
  // Expect calls during shutdown.
  EXPECT_CALL(*mock_connection1, removeConnectionCallbacks(_)).Times(testing::AtMost(1));
  EXPECT_CALL(*mock_connection1, close(_)).Times(testing::AtMost(1));

  // Set up connection expectations for mock_connection3.
  EXPECT_CALL(*mock_connection3, id()).WillRepeatedly(Return(3));
  EXPECT_CALL(*mock_connection3, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection3, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection3, connect());
  EXPECT_CALL(*mock_connection3, addReadFilter(_));
  EXPECT_CALL(*mock_connection3, write(_, _))
      .Times(1)
      .WillOnce([](Buffer::Instance& buffer, bool) -> void {
        // Drain the buffer to simulate actual write.
        buffer.drain(buffer.length());
      });
  // Expect calls during shutdown.
  EXPECT_CALL(*mock_connection3, removeConnectionCallbacks(_)).Times(testing::AtMost(1));
  EXPECT_CALL(*mock_connection3, close(_)).Times(testing::AtMost(1));

  // Set up connection attempts with host-specific expectations.
  // We need to transfer ownership of the connections properly.
  // The lambda will be called multiple times, so we use a counter to track which call we're on.
  int call_count = 0;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_))
      .WillRepeatedly([&call_count, &mock_connection1, &mock_connection3, mock_host1, mock_host2,
                       mock_host3](Upstream::LoadBalancerContext* context)
                          -> Upstream::MockHost::MockCreateConnectionData {
        auto* reverse_context =
            dynamic_cast<ReverseConnection::ReverseConnectionLoadBalancerContext*>(context);
        EXPECT_NE(reverse_context, nullptr);

        auto override_host = reverse_context->overrideHostToSelect();
        EXPECT_TRUE(override_host.has_value());

        std::string host_address = std::string(override_host->host);

        Upstream::MockHost::MockCreateConnectionData result;
        if (host_address == "192.168.1.1") {
          // First host: success - transfer ownership of mock_connection1
          // Transfer ownership only on the first call for this host.
          if (mock_connection1) {
            result.connection_ = mock_connection1.release();
          } else {
            result.connection_ = nullptr; // Already used.
          }
          result.host_description_ = mock_host1;
        } else if (host_address == "192.168.1.2") {
          // Second host: failure - no connection
          result.connection_ = nullptr;
          result.host_description_ = mock_host2;
        } else if (host_address == "192.168.1.3") {
          // Third host: success - transfer ownership of mock_connection3
          // Transfer ownership only on the first call for this host.
          if (mock_connection3) {
            result.connection_ = mock_connection3.release();
          } else {
            result.connection_ = nullptr; // Already used.
          }
          result.host_description_ = mock_host3;
        } else {
          // Unexpected host.
          EXPECT_TRUE(false) << "Unexpected host address: " << host_address;
          result.connection_ = nullptr;
          result.host_description_ = mock_host2;
        }
        call_count++;
        return result;
      });

  // Create 1 connection per host.
  RemoteClusterConnectionConfig cluster_config("test-cluster", 1);

  // Call maintainClusterConnections which will attempt connections to all hosts.
  maintainClusterConnections("test-cluster", cluster_config);

  // Verify final stats.
  auto stat_map = extension_->getCrossWorkerStatMap();

  // Verify connecting stats for successful connections.
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"], 1); // Success
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.3.connecting"], 1); // Success

  // Verify cannot_connect stats for failed connection.
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.2.cannot_connect"],
            1); // Failed

  // Verify cluster-level stats for test-cluster.
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"],
            2); // 2 successful connections
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.cannot_connect"],
            1); // 1 failed connection

  // Verify that only 2 connection wrappers were created (for successful connections)
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 2);

  // Verify that wrappers are mapped to successful hosts only.
  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 2);

  // Count hosts in the mapping.
  std::set<std::string> mapped_hosts;
  for (const auto& [wrapper, host] : wrapper_to_host_map) {
    mapped_hosts.insert(host);
  }
  EXPECT_THAT(mapped_hosts, UnorderedElementsAre("192.168.1.1", "192.168.1.3"));
}

// Test removeStaleHostAndCloseConnections removes host and closes connections.
TEST_F(ReverseConnectionIOHandleTest, RemoveStaleHostAndCloseConnections) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with multiple hosts.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host1 = createMockHost("192.168.1.1");
  auto mock_host2 = createMockHost("192.168.1.2");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host1);
  (*host_map)["192.168.1.2"] = std::const_pointer_cast<Upstream::Host>(mock_host2);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Set up successful connections for both hosts.
  auto mock_connection1 = getDeletableConn();
  Upstream::MockHost::MockCreateConnectionData success_conn_data1;
  success_conn_data1.connection_ = mock_connection1.get();
  success_conn_data1.host_description_ = mock_host1;

  auto mock_connection2 = getDeletableConn();
  Upstream::MockHost::MockCreateConnectionData success_conn_data2;
  success_conn_data2.connection_ = mock_connection2.get();
  success_conn_data2.host_description_ = mock_host2;

  // Set up connection attempts with host-specific expectations.
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_))
      .WillRepeatedly([&](Upstream::LoadBalancerContext* context) {
        // Cast to our custom context to get the host address.
        auto* reverse_context =
            dynamic_cast<ReverseConnection::ReverseConnectionLoadBalancerContext*>(context);
        EXPECT_NE(reverse_context, nullptr);

        auto override_host = reverse_context->overrideHostToSelect();
        EXPECT_TRUE(override_host.has_value());

        std::string host_address = std::string(override_host->host);

        if (host_address == "192.168.1.1") {
          return success_conn_data1; // First host: success
        } else if (host_address == "192.168.1.2") {
          return success_conn_data2; // Second host: success
        } else {
          // Unexpected host.
          EXPECT_TRUE(false) << "Unexpected host address: " << host_address;
          return success_conn_data1; // Default fallback
        }
      });

  mock_connection1.release();
  mock_connection2.release();

  // First call maintainClusterConnections to create HostConnectionInfo entries and connection.
  // wrappers
  RemoteClusterConnectionConfig cluster_config("test-cluster", 1);
  maintainClusterConnections("test-cluster", cluster_config);

  // Verify both hosts are initially present.
  EXPECT_THAT(getHostToConnInfoMap(), UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.2")));

  // Verify that connection wrappers were created by maintainClusterConnections.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 2); // One wrapper per host
  EXPECT_EQ(getConnWrapperToHostMap().size(), 2);

  // Call removeStaleHostAndCloseConnections to remove host 192.168.1.1
  removeStaleHostAndCloseConnections("192.168.1.1");

  // Verify that host 192.168.1.1 is still in host_to_conn_info_map_
  // (removeStaleHostAndCloseConnections doesn't remove it)
  EXPECT_THAT(getHostToConnInfoMap(), UnorderedElementsAre(Key("192.168.1.1"), Key("192.168.1.2")));

  // Tracking drops immediately; the wrapper is deferred-deleted.
  EXPECT_EQ(getConnectionWrappers().size(), 1);   // Only host 192.168.1.2's wrapper remains
  EXPECT_EQ(getConnWrapperToHostMap().size(), 1); // Only host 192.168.1.2's mapping remains

  // Verify that host 192.168.1.2's wrapper is still present and unaffected
  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);
  EXPECT_EQ(wrapper_to_host_map.begin()->second, "192.168.1.2"); // Only 192.168.1.2 should remain

  // Drain deferred deletes so the removed wrapper is destroyed without leaking into TearDown.
  dispatcher_.clearDeferredDeleteList();
}

// Test read() method - should delegate to base class.
TEST_F(ReverseConnectionIOHandleTest, ReadMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Create a buffer to read into.
  Buffer::OwnedImpl buffer;

  // Call read() - should delegate to base class implementation.
  auto result = io_handle_->read(buffer, std::optional<uint64_t>(100));

  // Should return a valid result.
  EXPECT_NE(result.err_, nullptr);
}

// Test write() method - should delegate to base class.
TEST_F(ReverseConnectionIOHandleTest, WriteMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Create a buffer to write from.
  Buffer::OwnedImpl buffer;
  buffer.add("test data");

  // Call write() - should delegate to base class implementation.
  auto result = io_handle_->write(buffer);

  // Should return a valid result.
  EXPECT_NE(result.err_, nullptr);
}

// Test connect() method - should delegate to base class.
TEST_F(ReverseConnectionIOHandleTest, ConnectMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // connect() is unused for reverse tunnels; it only forwards to the base socket. Do not assert
  // errno — the outcome depends on whatever happens to be listening on the target address.
  auto address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 1);
  io_handle_->connect(address);
}

// Test onEvent() method - should delegate to base class.
TEST_F(ReverseConnectionIOHandleTest, OnEventMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Call onEvent() with a mock event - no-op.
  io_handle_->onEvent(Network::ConnectionEvent::LocalClose);
}

// Test RCConnectionWrapper::onEvent with null connection.
TEST_F(ReverseConnectionIOHandleTest, RCConnectionWrapperOnEventWithNullConnection) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Release the connection to make it null.
  wrapper.releaseConnection();

  // Call onEvent with RemoteClose event - should handle null connection gracefully.
  wrapper.onEvent(Network::ConnectionEvent::RemoteClose);
}

// onConnectionDone Unit Tests

// Early returns in onConnectionDone without calling initiateOneReverseConnection.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneEarlyReturns) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Test 1.1: Null wrapper - should return early
  io_handle_->onConnectionDone("test-conn-id", HandshakeOutcome::failure("test error"), nullptr,
                               false);

  // Verify no stats were updated.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map.size(), 0);

  // Test 1.2: Empty conn_wrapper_to_host_map_ - should return early
  // Create a dummy wrapper pointer (we can't easily mock RCConnectionWrapper directly)
  RCConnectionWrapper* wrapper_ptr = reinterpret_cast<RCConnectionWrapper*>(0x12345678);

  // Verify the map is empty.
  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 0);

  io_handle_->onConnectionDone("test-conn-id", HandshakeOutcome::failure("test error"), wrapper_ptr,
                               false);

  // Verify no stats were updated.
  stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map.size(), 0);

  // Test 1.3: Empty host_to_conn_info_map_ - should return early after finding wrapper
  // First add wrapper to the map but no host info.
  addWrapperToHostMap(wrapper_ptr, "192.168.1.1");

  // Verify host info map is empty.
  const auto& host_to_conn_info_map = getHostToConnInfoMap();
  EXPECT_EQ(host_to_conn_info_map.size(), 0);

  io_handle_->onConnectionDone("test-conn-id", HandshakeOutcome::failure("test error"), wrapper_ptr,
                               false);

  // Verify wrapper was removed from map but no stats updated.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map.size(), 0);
}

// Connection success scenario - test stats and wrapper creation and mapping.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneSuccess) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entry.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Create a successful connection.
  auto mock_connection = setupMockConnection();

  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Verify initial state - no established connections yet.
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);

  // Call onConnectionDone to simulate successful connection completion.
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr, false);

  // Verify wrapper was removed from tracking (cleanup should happen)
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify that connection was pushed to established_connections_
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);
}

// Success still enqueues even when the listener does not currently want reads.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneSuccessWhenListenerDisabled) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  // Overload-manager style disable: cancel pending events and clear want-read.
  io_handle_->enableFileEvents(0);
  EXPECT_FALSE(listenerWantRead());

  // Mock cluster and single host.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  ASSERT_EQ(getConnectionWrappers().size(), 1);
  RCConnectionWrapper* wrapper_ptr = getConnectionWrappers()[0].get();
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr, false);

  // Queued even though the listener is disabled; re-enable will re-arm via maybePushConn.
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);
  EXPECT_FALSE(listenerWantRead());
}

// Pipe address host exercises the log branch that prints address without a port.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionLogsWithoutPort) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  auto mock_host = createMockPipeHost("/tmp/rev.sock");
  addHostConnectionInfo("10.0.0.9", "test-cluster", 1);
  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "10.0.0.9", mock_host);
  EXPECT_EQ(getConnectionWrappers().size(), 1);
}

// Test 3: Connection failure and recovery scenario.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneFailureAndRecovery) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entry.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Step 1: Create initial connection.
  auto mock_connection1 = setupMockConnection();

  Upstream::MockHost::MockCreateConnectionData success_conn_data1;
  success_conn_data1.connection_ = mock_connection1.get();
  success_conn_data1.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data1));

  mock_connection1.release();

  // Call initiateOneReverseConnection to create the wrapper.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Get the wrapper.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Verify host and cluster stats after connection initiation.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"], 1);

  // Step 2: Simulate connection failure by calling onConnectionDone with error.
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::failure("connection timeout"), wrapper_ptr, true);

  // Verify wrapper was removed from tracking maps after failure.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify failure stats - onConnectionDone should have called trackConnectionFailure.
  stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.failed"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.backoff"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"],
            0); // Should be decremented
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.failed"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.backoff"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"],
            0); // Should be decremented

  // Verify host is now in backoff.
  EXPECT_FALSE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));

  // Step 3: Create a new connection for recovery.
  auto mock_connection2 = setupMockConnection();

  Upstream::MockHost::MockCreateConnectionData success_conn_data2;
  success_conn_data2.connection_ = mock_connection2.get();
  success_conn_data2.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data2));

  mock_connection2.release();

  // Call initiateOneReverseConnection again for recovery.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify new wrapper was created and mapped.
  const auto& connection_wrappers2 = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers2.size(), 1);

  const auto& wrapper_to_host_map2 = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map2.size(), 1);

  RCConnectionWrapper* wrapper_ptr2 = connection_wrappers2[0].get();
  EXPECT_EQ(wrapper_to_host_map2.at(wrapper_ptr2), "192.168.1.1");

  // Verify stats after the recovery dial. The dial does not reset the backoff, so the host stays in
  // backoff and is not yet recovered until the verified success in Step 4.
  stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"],
            1); // New connection
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"],
            1); // New connection
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.backoff"],
            1); // Still in backoff until success
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.backoff"],
            1); // Still in backoff until success
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.recovered"],
            0); // Not recovered until success
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.recovered"],
            0); // Not recovered until success

  // Step 4: Simulate connection success (recovery) by calling onConnectionDone with success.
  io_handle_->onConnectionDone(std::string(wrapper_ptr2->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr2, false);

  // Verify wrapper was removed from tracking maps after success.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify recovery stats - onConnectionDone should have called resetHostBackoff.
  stat_map = extension_->getCrossWorkerStatMap();

  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connected"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.recovered"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.backoff"], 0);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"],
            0); // Should be decremented
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.failed"],
            1); // Terminal failure gauge is cumulative, so the earlier failure is retained
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connected"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.recovered"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.backoff"], 0);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"],
            0); // Should be decremented
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.failed"],
            1); // Terminal failure gauge is cumulative, so the earlier failure is retained

  // Verify host is no longer in backoff.
  EXPECT_TRUE(shouldAttemptConnectionToHost("192.168.1.1", "test-cluster"));

  // Verify final state - all maps should be clean.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify host info is still present (should not be removed)
  const auto& host_to_conn_info_map = getHostToConnInfoMap();
  EXPECT_THAT(host_to_conn_info_map, UnorderedElementsAre(Key("192.168.1.1")));
}

// Test downstream connection closure and re-initiation.
TEST_F(ReverseConnectionIOHandleTest, OnDownstreamConnectionClosedTriggersReInitiation) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  // Create HostConnectionInfo entry.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Step 1: Create initial connection.
  auto mock_connection = setupMockConnection();

  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Verify initial state - no established connections yet.
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);

  // Step 2: Simulate successful connection completion.
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr, false);

  // Verify wrapper was removed from tracking (cleanup should happen)
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify that connection was pushed to established_connections_
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);

  // Step 3: Get the actual connection key that was used for tracking.
  // The connection key should be the local address of the connection.
  auto host_it = getHostToConnInfoMap().find("192.168.1.1");
  EXPECT_NE(host_it, getHostToConnInfoMap().end());

  // The connection key should have been added during onConnectionDone.
  // Let's find what connection key was actually used.
  std::string connection_key;
  if (!host_it->second.connection_keys.empty()) {
    connection_key = *host_it->second.connection_keys.begin();
    ENVOY_LOG_MISC(debug, "Found connection key: {}", connection_key);
  } else {
    // If no connection key was added, use a mock one for testing.
    connection_key = "192.168.1.1:12345";
    ENVOY_LOG_MISC(debug, "No connection key found, using mock: {}", connection_key);
  }

  // Step 4: Simulate downstream connection closure.
  io_handle_->onDownstreamConnectionClosed(connection_key, /*connection_id=*/12345);

  // Verify connection key is removed from host tracking.
  host_it = getHostToConnInfoMap().find("192.168.1.1");
  EXPECT_NE(host_it, getHostToConnInfoMap().end());
  EXPECT_FALSE(host_it->second.connection_keys.contains(connection_key));

  // Step 5: Set up expectation for new connection attempts.
  auto mock_connection2 = setupMockConnection();

  Upstream::MockHost::MockCreateConnectionData success_conn_data2;
  success_conn_data2.connection_ = mock_connection2.get();
  success_conn_data2.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data2));

  mock_connection2.release();

  // Step 6: Trigger maintenance cycle to verify re-initiation.
  RemoteClusterConnectionConfig cluster_config("test-cluster", 1);

  maintainClusterConnections("test-cluster", cluster_config);

  // Since the connection key was removed, the host should need a new connection.
  // and initiateOneReverseConnection should be called again

  // Verify that a new wrapper was created.
  const auto& connection_wrappers2 = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers2.size(), 1);

  const auto& wrapper_to_host_map2 = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map2.size(), 1);

  RCConnectionWrapper* wrapper_ptr2 = connection_wrappers2[0].get();
  EXPECT_EQ(wrapper_to_host_map2.at(wrapper_ptr2), "192.168.1.1");

  // Verify stats show new connection attempt.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connecting"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connecting"], 1);
}

// For a host that needs N>1 connections, the establishment episode timestamp must survive the
// 2..N-1 handshake completions and only clear once the target connection count is reached.
TEST_F(ReverseConnectionIOHandleTest, EpisodeInitiationTimeClearedOnlyAtTargetCount) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // Host wants two connections; simulate the first dial already having stamped the episode time.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);
  getMutableHostConnectionInfo("192.168.1.1").episode_initiation_time_ms = 1000;

  // Completes one handshake with a distinct local address (so it yields a distinct connection key).
  auto complete_one_handshake = [&](uint32_t local_port) {
    auto mock_connection = setupMockConnection();
    auto local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", local_port);
    auto remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
    auto provider = std::make_shared<Network::ConnectionInfoSetterImpl>(local, remote);
    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [provider]() -> const Network::ConnectionInfoProvider& { return *provider; });

    auto host = createMockHost("192.168.1.1");
    const std::string conn_key = fmt::format("test-conn-id-{}", local_port);
    auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                         host, "test-cluster", conn_key);
    RCConnectionWrapper* wrapper_ptr = wrapper.get();
    addWrapperToHostMap(wrapper_ptr, "192.168.1.1");
    pushConnectionWrapper(std::move(wrapper));
    io_handle_->onConnectionDone(conn_key, HandshakeOutcome::success(), wrapper_ptr, false);
  };

  // First handshake completes: still below target, timestamp must remain.
  complete_one_handshake(11111);
  ASSERT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 1u);
  EXPECT_TRUE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_EQ(*getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms, 1000);

  // Second handshake reaches the target: timestamp is cleared, ending the episode.
  complete_one_handshake(22222);
  ASSERT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 2u);
  EXPECT_FALSE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
}

TEST_F(ReverseConnectionIOHandleTest, SkipNewConnectionIfAttemptInProgress) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  // Set up priority set with hosts.
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  // Create host map with a host.
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);

  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).Times(0);

  // Create HostConnectionInfo entry.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Simulate a upstream connection in connecting state.
  io_handle_->updateConnectionState("192.168.1.1", "test-cluster", "fake_pending_key",
                                    ReverseConnectionState::Connecting);

  RemoteClusterConnectionConfig cluster_config("test-cluster", 1);
  maintainClusterConnections("test-cluster", cluster_config);

  EXPECT_EQ(getConnectionWrappers().size(), 0);
}

// Bind to address must be no-op for reverse connection io handle.
TEST_F(ReverseConnectionIOHandleTest, ReverseConnectionIoHandleBindMustBeNoOp) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  auto address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 0);

  // Set up the api mocks any call here fails the test.
  StrictMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);

  auto result = io_handle_->bind(address);
  EXPECT_EQ(result.return_value_, 0);
  EXPECT_EQ(result.errno_, 0);
}

// Test ReverseConnectionIOHandle::close() method.
TEST_F(ReverseConnectionIOHandleTest, CloseMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());

  int initial_fd = io_handle_->fdDoNotUse();
  EXPECT_GE(initial_fd, 0);

  auto result = io_handle_->close();
  EXPECT_EQ(result.return_value_, 0);
  EXPECT_EQ(io_handle_->fdDoNotUse(), -1);
  EXPECT_FALSE(listenerWantRead());
}

// Test ReverseConnectionIOHandle::cleanup() method.
TEST_F(ReverseConnectionIOHandleTest, CleanupMethod) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());

  // Add some host connection info.
  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);
  addHostConnectionInfo("192.168.1.2", "test-cluster", 1);

  EXPECT_EQ(getHostToConnInfoMap().size(), 2);

  cleanup();

  EXPECT_FALSE(listenerWantRead());
  EXPECT_EQ(getHostToConnInfoMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  // cleanup resets file events but does not close the main socket FD.
  EXPECT_GE(io_handle_->fdDoNotUse(), 0);
}

// Test cleanup() closes any established connections in the queue.
TEST_F(ReverseConnectionIOHandleTest, CleanupClosesEstablishedConnections) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Create two mock connections and add them to the established queue.
  // 1) An open connection should be closed with FlushWrite.
  {
    auto open_conn = getDeletableConn();
    EXPECT_CALL(*open_conn, state()).WillOnce(Return(Network::Connection::State::Open));
    EXPECT_CALL(*open_conn, close(Network::ConnectionCloseType::FlushWrite));
    addConnectionToEstablishedQueue(std::move(open_conn));
  }
  // 2) A closed connection should not be closed again.
  {
    auto closed_conn = getDeletableConn();
    EXPECT_CALL(*closed_conn, state()).WillOnce(Return(Network::Connection::State::Closed));
    // No close() expected for closed connection.
    addConnectionToEstablishedQueue(std::move(closed_conn));
  }

  // Call cleanup and ensure queue is drained without crashes.
  EXPECT_GT(getEstablishedConnectionsSize(), 0);
  cleanup();
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
}

// Test that cleanup() resets file events so a pending activation cannot fire after teardown.
TEST_F(ReverseConnectionIOHandleTest, CleanupResetsFileEvents) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  int callback_call_count = 0;
  Event::FileReadyCb mock_callback = [&callback_call_count](uint32_t) -> absl::Status {
    callback_call_count++;
    return absl::OkStatus();
  };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());

  cleanup();
  EXPECT_FALSE(listenerWantRead());

  dispatcher_.run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(callback_call_count, 0);
}

// Test initializeFileEvent early-return path when already started (after reset).
TEST_F(ReverseConnectionIOHandleTest, InitializeFileEventSkipWhenAlreadyStarted) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Event::FileReadyCb cb = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(isReverseConnStarted());

  // Must reset before re-init (same contract as ~TcpListenerImpl).
  io_handle_->resetFileEvents();
  const int fd_before = io_handle_->fdDoNotUse();
  io_handle_->initializeFileEvent(dispatcher_, cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_EQ(fd_before, io_handle_->fdDoNotUse());
  EXPECT_TRUE(isReverseConnStarted());
}

// Test maintainReverseConnections early return when src_node_id is empty.
TEST_F(ReverseConnectionIOHandleTest, MaintainReverseConnectionsMissingSrcNodeId) {
  ReverseConnectionSocketConfig cfg;
  cfg.src_cluster_id = "test-cluster";
  cfg.src_node_id = ""; // Intentionally empty
  cfg.remote_clusters.push_back(RemoteClusterConnectionConfig("remote", 1));

  io_handle_ = createTestIOHandle(cfg);
  EXPECT_NE(io_handle_, nullptr);
  maintainReverseConnections();
}

// While the hot-restart parent is still accepting, maintainReverseConnections() must not dial and
// should re-arm the retry timer for a short re-check instead.
TEST_F(ReverseConnectionIOHandleTest, MaintainReverseConnectionsDefersWhileParentAccepting) {
  setupThreadLocalSlot();

  // Give the extension a server whose hot restart reports the parent still accepting.
  NiceMock<Server::MockInstance> server;
  EXPECT_CALL(server.hot_restart_, parentStopAcceptingRequested()).WillRepeatedly(Return(false));
  extension_->onServerInitialized(server);

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Create the retry timer via initializeFileEvent; the initial maintenance pass must defer, so the
  // timer is enabled with the short re-check interval and no cluster dial is attempted.
  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);

  Event::FileReadyCb cb = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
}

// After the drain request is sent, maintainReverseConnections() arms a fixed propagation
// grace timer before dialing so the parent can process the RPC and stop listeners.
TEST_F(ReverseConnectionIOHandleTest, MaintainReverseConnectionsDefersForDrainPropagationGrace) {
  setupThreadLocalSlot();

  NiceMock<Server::MockInstance> server;
  // First maintenance pass still sees the parent accepting; after the re-check the drain
  // request has been sent.
  EXPECT_CALL(server.hot_restart_, parentStopAcceptingRequested())
      .WillOnce(Return(false))
      .WillRepeatedly(Return(true));
  extension_->onServerInitialized(server);

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);

  Event::FileReadyCb cb = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  // Re-check after the drain request: schedule the fixed grace period, still no dial.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(50), _));
  mock_timer->invokeCallback();
}

// Test maintainClusterConnections early return when cluster is not found.
TEST_F(ReverseConnectionIOHandleTest, MaintainClusterConnectionsNoCluster) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  RemoteClusterConnectionConfig cluster_cfg{"missing-cluster", 1};
  // Default mock ClusterManager returns nullptr for unknown cluster.
  maintainClusterConnections("missing-cluster", cluster_cfg);
}

// Test shouldAttemptConnectionToHost creates host entry on-demand and returns true.
TEST_F(ReverseConnectionIOHandleTest, ShouldAttemptConnectionCreatesHostEntry) {
  // Set up TLS registry to provide a time source for getTimeSource().
  setupThreadLocalSlot();
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  EXPECT_TRUE(shouldAttemptConnectionToHost("10.0.0.5", "cluster-x"));
  const auto& map = getHostToConnInfoMap();
  EXPECT_THAT(map, Contains(Key("10.0.0.5")));
}

// Test maybeUpdateHostsMappingsAndConnections removes stale hosts.
TEST_F(ReverseConnectionIOHandleTest, MaybeUpdateHostsRemovesStaleHosts) {
  // Ensure a valid time source via TLS registry.
  setupThreadLocalSlot();
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Initial set of hosts: a, b
  maybeUpdateHostsMappingsAndConnections("c1", std::vector<std::string>{"a", "b"});
  EXPECT_EQ(getHostToConnInfoMap().size(), 2);

  // Updated set: only a → b should be removed.
  maybeUpdateHostsMappingsAndConnections("c1", std::vector<std::string>{"a"});
  const auto& map = getHostToConnInfoMap();
  EXPECT_THAT(map, UnorderedElementsAre(Key("a")));
}

// Lightly exercise read/write/connect wrappers for coverage.
TEST_F(ReverseConnectionIOHandleTest, ReadWriteConnectCoverage) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  Buffer::OwnedImpl buf("hello");
  (void)io_handle_->write(buf);
  Buffer::OwnedImpl rbuf;
  (void)io_handle_->read(rbuf, std::optional<uint64_t>(64));

  auto addr = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 0);
  (void)io_handle_->connect(addr);
}

// Test ReverseConnectionIOHandle::onAboveWriteBufferHighWatermark method (no-op)
TEST_F(ReverseConnectionIOHandleTest, OnAboveWriteBufferHighWatermark) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Call onAboveWriteBufferHighWatermark - should be a no-op.
  io_handle_->onAboveWriteBufferHighWatermark();
  // The test passes if no exceptions are thrown.
}

// Test ReverseConnectionIOHandle::onBelowWriteBufferLowWatermark method (no-op)
TEST_F(ReverseConnectionIOHandleTest, OnBelowWriteBufferLowWatermark) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Call onBelowWriteBufferLowWatermark - should be a no-op.
  io_handle_->onBelowWriteBufferLowWatermark();
  // The test passes if no exceptions are thrown.
}

// Test updateStateGauge() method with unknown state.
TEST_F(ReverseConnectionIOHandleTest, UpdateStateGaugeWithUnknownState) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

  // Create a test IO handle with extension.
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // First ensure host entry exists so the updateConnectionState call doesn't fail.
  addHostConnectionInfo("test-host", "test-cluster", 1);

  // Call updateConnectionState with an unknown state value.
  // We'll use a value that's not in the enum to trigger the default case.
  io_handle_->updateConnectionState("test-host", "test-cluster", "test-key",
                                    static_cast<ReverseConnectionState>(999));

  // Verify that the unknown state was handled correctly by checking if a gauge was created
  // with "unknown" suffix.
  auto stat_map = extension_->getCrossWorkerStatMap();

  // The unknown state should have been handled and a gauge with "unknown" suffix should exist.
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.test-host.unknown"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.unknown"], 1);
}

// accept() with an empty queue returns nullptr.
TEST_F(ReverseConnectionIOHandleTest, AcceptEmptyQueue) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);
  auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
  EXPECT_EQ(result, nullptr);
}

// Successful accept with address parameters.
TEST_F(ReverseConnectionIOHandleTest, AcceptMethodSuccessfulWithAddress) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  auto mock_connection = setupMockConnection();

  auto mock_remote_address =
      std::make_shared<Network::Address::Ipv4Instance>("192.168.1.100", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly(
          [mock_remote_address, mock_local_address]() -> const Network::ConnectionInfoProvider& {
            static auto mock_provider = std::make_unique<Network::ConnectionInfoSetterImpl>(
                mock_local_address, mock_remote_address);
            return *mock_provider;
          });

  EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

  addConnectionToEstablishedQueue(std::move(mock_connection));

  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);
  auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);

  EXPECT_NE(result, nullptr);
  EXPECT_EQ(addrlen, sizeof(addr));
  EXPECT_EQ(addr.sin_family, AF_INET);
}

// Address handling edge cases in accept().
TEST_F(ReverseConnectionIOHandleTest, AcceptMethodAddressHandlingEdgeCases) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Address buffer too small for remote address.
  {
    auto mock_connection = setupMockConnection();

    auto mock_remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("192.168.1.101", 8080);
    auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12346);

    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [mock_remote_address, mock_local_address]() -> const Network::ConnectionInfoProvider& {
              static auto mock_provider = std::make_unique<Network::ConnectionInfoSetterImpl>(
                  mock_local_address, mock_remote_address);
              return *mock_provider;
            });

    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

    addConnectionToEstablishedQueue(std::move(mock_connection));

    struct sockaddr_in addr;
    socklen_t addrlen = 1; // Too small
    auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);

    EXPECT_NE(result, nullptr);
    EXPECT_GT(addrlen, 1);
  }

  // No remote address, fallback to synthetic address.
  {
    auto mock_connection = setupMockConnection();

    auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12347);

    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly([mock_local_address]() -> const Network::ConnectionInfoProvider& {
          static auto mock_provider =
              std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, nullptr);
          return *mock_provider;
        });

    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

    addConnectionToEstablishedQueue(std::move(mock_connection));

    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);

    EXPECT_NE(result, nullptr);
    EXPECT_EQ(addrlen, sizeof(addr));
    EXPECT_EQ(addr.sin_family, AF_INET);
    EXPECT_EQ(addr.sin_addr.s_addr, htonl(INADDR_LOOPBACK));
  }

  // Synthetic address buffer too small.
  {
    auto mock_connection = setupMockConnection();

    auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12348);

    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly([mock_local_address]() -> const Network::ConnectionInfoProvider& {
          static auto mock_provider =
              std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, nullptr);
          return *mock_provider;
        });

    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

    addConnectionToEstablishedQueue(std::move(mock_connection));

    struct sockaddr_in addr;
    socklen_t addrlen = 1; // Too small
    auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);

    EXPECT_NE(result, nullptr);
    EXPECT_GT(addrlen, 1);
  }
}

// Socket and file descriptor failures in accept().
TEST_F(ReverseConnectionIOHandleTest, AcceptMethodSocketAndFdFailures) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Original socket isOpen() == false trips RELEASE_ASSERT in accept().
  // Covered by death/assert path in production; here exercise dup failure instead.

  // Failed to duplicate file descriptor.
  {
    auto mock_connection = getDeletableConn();

    auto mock_socket_ptr = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();

    EXPECT_CALL(*mock_io_handle, resetFileEvents()).WillRepeatedly(Return());
    EXPECT_CALL(*mock_io_handle, isOpen()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_io_handle, duplicate()).WillRepeatedly([]() {
      return std::unique_ptr<Network::IoHandle>(nullptr);
    });

    EXPECT_CALL(*mock_socket_ptr, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
    EXPECT_CALL(*mock_socket_ptr, isOpen()).WillRepeatedly(Return(true));

    mock_socket_ptr->io_handle_ = std::move(mock_io_handle);

    auto mock_socket = std::unique_ptr<Network::ConnectionSocket>(mock_socket_ptr.release());
    EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(mock_socket));

    auto mock_remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("192.168.1.104", 8080);
    auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12351);

    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [mock_remote_address, mock_local_address]() -> const Network::ConnectionInfoProvider& {
              static auto mock_provider = std::make_unique<Network::ConnectionInfoSetterImpl>(
                  mock_local_address, mock_remote_address);
              return *mock_provider;
            });
    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

    // Track the key so dropTunnelFromTracking on dup failure has something to erase.
    addHostConnectionInfo("192.168.1.104", "test-cluster", 1);
    getMutableHostConnectionInfo("192.168.1.104").connection_keys.insert("127.0.0.1:12351");

    addConnectionToEstablishedQueue(std::move(mock_connection), nullptr, "127.0.0.1:12351");

    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(getHostConnectionInfo("192.168.1.104").connection_keys.empty());
  }

  // duplicate() returned a handle, but the peer closed the fd underneath it: the accepted socket
  // would be dead on arrival, so accept() must reject it exactly like a null duplicate.
  {
    auto mock_connection = getDeletableConn();

    auto mock_socket_ptr = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();

    EXPECT_CALL(*mock_io_handle, resetFileEvents()).WillRepeatedly(Return());
    EXPECT_CALL(*mock_io_handle, isOpen()).WillRepeatedly(Return(true));
    EXPECT_CALL(*mock_io_handle, duplicate()).WillRepeatedly([]() {
      auto closed_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
      EXPECT_CALL(*closed_handle, isOpen()).WillRepeatedly(Return(false));
      return closed_handle;
    });

    EXPECT_CALL(*mock_socket_ptr, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
    EXPECT_CALL(*mock_socket_ptr, isOpen()).WillRepeatedly(Return(true));

    mock_socket_ptr->io_handle_ = std::move(mock_io_handle);

    auto mock_socket = std::unique_ptr<Network::ConnectionSocket>(mock_socket_ptr.release());
    EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(mock_socket));

    auto mock_remote_address =
        std::make_shared<Network::Address::Ipv4Instance>("192.168.1.105", 8080);
    auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12352);

    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [mock_remote_address, mock_local_address]() -> const Network::ConnectionInfoProvider& {
              static auto mock_provider = std::make_unique<Network::ConnectionInfoSetterImpl>(
                  mock_local_address, mock_remote_address);
              return *mock_provider;
            });
    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

    addHostConnectionInfo("192.168.1.105", "test-cluster", 1);
    getMutableHostConnectionInfo("192.168.1.105").connection_keys.insert("127.0.0.1:12352");

    addConnectionToEstablishedQueue(std::move(mock_connection), nullptr, "127.0.0.1:12352");

    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(getHostConnectionInfo("192.168.1.105").connection_keys.empty());
  }
}

// accept() requires a real address buffer: the listener always supplies one, so a null buffer is a
// caller bug rather than a runtime condition to tolerate.
TEST_F(ReverseConnectionIOHandleTest, AcceptRejectsNullAddressBuffer) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  EXPECT_DEATH(io_handle_->accept(nullptr, nullptr), "addr and addrlen must be valid");
}

// A queued connection found closed by accept() releases its tunnel key so the host is redialed
// rather than counting a phantom tunnel toward the target forever.
TEST_F(ReverseConnectionIOHandleTest, AcceptReleasesKeyWhenQueuedConnectionClosed) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // Register a host with the connection key the queued connection will report as its local address.
  const std::string connection_key = "127.0.0.1:12360";
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);
  getMutableHostConnectionInfo("192.168.1.1").connection_keys.insert(connection_key);
  ASSERT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 1u);

  // Queue a connection whose socket is not open, matching the registered key.
  auto mock_connection = getDeletableConn();
  auto mock_socket_ptr = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  EXPECT_CALL(*mock_io_handle, isOpen()).WillRepeatedly(Return(true));
  EXPECT_CALL(*mock_socket_ptr, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket_ptr, isOpen()).WillRepeatedly(Return(false));
  mock_socket_ptr->io_handle_ = std::move(mock_io_handle);
  auto mock_socket = std::unique_ptr<Network::ConnectionSocket>(mock_socket_ptr.release());
  EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(mock_socket));

  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12360);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  addConnectionToEstablishedQueue(std::move(mock_connection), nullptr, connection_key);

  // accept() finds the connection closed, returns nullptr, and releases the key.
  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);
  auto result = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
  EXPECT_EQ(result, nullptr);
  EXPECT_FALSE(getHostConnectionInfo("192.168.1.1").connection_keys.contains(connection_key));
}

// Tests the case where dynamic_cast succeeds and SSL_set_quiet_shutdown is called.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneTlsConnectionQuietShutdownSuccess) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Create a mock connection with TLS.
  auto mock_connection = setupMockConnection();

  // Create a mock SSL object to verify SSL_set_quiet_shutdown is called.
  bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()));
  ASSERT_NE(ctx.get(), nullptr);
  SSL* mock_ssl = SSL_new(ctx.get());
  ASSERT_NE(mock_ssl, nullptr);

  // Create MockSslHandshakerImpl that extends the real SslHandshakerImpl.
  // This will make the dynamic_cast succeed.
  // Pass the SSL object to the constructor so it doesn't crash.
  auto mock_ssl_handshaker = std::make_shared<MockSslHandshakerImpl>(mock_ssl);

  // Mock ssl() to return MockSslHandshakerImpl.
  EXPECT_CALL(*mock_connection, ssl()).WillOnce(Return(mock_ssl_handshaker));

  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Initiate connection to create wrapper.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();

  // Before calling onConnectionDone, verify quiet_shutdown is not set (default is 0).
  EXPECT_EQ(SSL_get_quiet_shutdown(mock_ssl), 0);

  // Call onConnectionDone with success - this should trigger the SSL quiet shutdown code path.
  // The dynamic_cast will succeed, and SSL_set_quiet_shutdown(ssl, 1) will be called.
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr, false);

  // Verify SSL_set_quiet_shutdown was called by checking the SSL object's quiet_shutdown flag.
  EXPECT_EQ(SSL_get_quiet_shutdown(mock_ssl), 1);

  // Verify wrapper was cleaned up.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  // Verify connection was queued.
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);

  // Verify stats show connected state.
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connected"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connected"], 1);
}

// Test onConnectionDone with TLS connection where dynamic_cast fails (mock doesn't derive from
// SslHandshakerImpl).
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneTlsConnectionDynamicCastFails) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  EXPECT_NE(io_handle_, nullptr);

  // Set up mock thread local cluster.
  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));

  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));

  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Create a mock connection WITH SSL (TLS connection).
  auto mock_connection = setupMockConnection();

  // Create a mock SSL connection info that does not derive from SslHandshakerImpl.
  // This will cause the dynamic_cast to fail.
  auto mock_ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();

  // Mock ssl() to return non-null, indicating TLS connection.
  EXPECT_CALL(*mock_connection, ssl()).WillRepeatedly(Return(mock_ssl_info));

  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Initiate connection to create wrapper.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();

  // Call onConnectionDone with success, this should trigger the SSL quiet shutdown code path.
  // Since we're using a mock SSL connection info that doesn't derive from SslHandshakerImpl,
  // the dynamic_cast will fail.
  io_handle_->onConnectionDone(std::string(wrapper_ptr->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper_ptr, false);

  // Verify wrapper was cleaned up.
  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  EXPECT_EQ(getConnectionWrappers().size(), 0);

  EXPECT_EQ(getEstablishedConnectionsSize(), 1);
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.connected"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.connected"], 1);
}

// close() followed by destruction must close the socket exactly once.
TEST_F(ReverseConnectionIOHandleTest, CloseNoDoubleCloseWhenOriginalEqualsFd) {
  auto config = createDefaultTestConfig();
  const os_fd_t test_fd =
      Api::OsSysCallsSingleton::get().socket(AF_INET, SOCK_STREAM, 0).return_value_;
  ASSERT_TRUE(SOCKET_VALID(test_fd));

  NiceMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
  EXPECT_CALL(mock_os_syscalls, close(test_fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto handle = std::make_unique<ReverseConnectionIOHandle>(test_fd, config, cluster_manager_,
                                                            *extension_, *stats_scope_);
  handle->close();
  handle.reset();
}

// Verify that after initializeFileEvent, close+destructor closes the socket FD exactly once.
TEST_F(ReverseConnectionIOHandleTest, CloseNoDoubleClose) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);

  NiceMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
  const os_fd_t fd = io_handle_->fdDoNotUse();
  EXPECT_CALL(mock_os_syscalls, close(fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  io_handle_->close();
  io_handle_.reset();
}

// markTunnelDrainingAndDialReplacement() drops the draining tunnel from tracking and arms the
// retry timer so the maintenance loop dials a replacement on the next dispatcher pass.
TEST_F(ReverseConnectionIOHandleTest, MarkTunnelDrainingDropsKeyAndDialsReplacement) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // Capture the retry timer created during initializeFileEvent so we can assert it is re-armed.
  // HostConnectionInfo construction also creates a setup-deadline timer afterward.
  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillOnce(Return(mock_timer))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  // Track a host with a single live tunnel.
  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  // The replacement is dialed immediately (0ms) rather than waiting for the periodic tick.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _));

  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, /*connection_id=*/42);

  // The draining tunnel is no longer tracked, leaving a deficit for the maintenance loop to fill.
  EXPECT_FALSE(getHostConnectionInfo(host).connection_keys.contains(connection_key));
}

// Unset maintain_interval uses the historical 10s re-check. initializeFileEvent immediately
// runs maintainReverseConnections, which re-arms the retry timer with that interval plus
// 15% upward jitter: 10000 + 3999 % 1500 = 10999.
TEST_F(ReverseConnectionIOHandleTest, DefaultMaintainInterval) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  uint64_t retry_timeout =
      ReverseConnectionUtility::addJitter(10000, 15, extension_->randomGenerator());
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(retry_timeout), _));

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
}

// The interval is only visible when the handle re-arms its retry timer, so this goes through
// createBootstrapExtension + socket() and checks the first enableTimer. 5s plus the
// fixture's fixed jitter is 5000 + 3999 % 750 = 5249. The unique_ptr is kept so the initiator's
// cached raw pointer stays valid.
TEST_F(ReverseConnectionIOHandleTest, MaintainIntervalPassedOnFromExtension) {
  auto socket_interface = std::make_unique<ReverseTunnelInitiator>();
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface extension_config;
  extension_config.mutable_maintain_interval()->set_seconds(5);
  auto extension = socket_interface->createBootstrapExtension(extension_config, context_);
  ASSERT_OK(extension);
  ASSERT_NE(*extension, nullptr);

  ReverseConnectionAddress::ReverseConnectionConfig config;
  config.src_cluster_id = "test-cluster";
  config.src_node_id = "test-node";
  config.src_tenant_id = "test-tenant";
  config.remote_cluster = "remote-cluster";
  config.connection_count = 1;

  auto reverse_address = std::make_shared<ReverseConnectionAddress>(config);
  auto socket = socket_interface->socket(Network::Socket::Type::Stream, reverse_address,
                                         Network::SocketCreationOptions{});
  ASSERT_NE(socket, nullptr);
  auto* reverse_handle = dynamic_cast<ReverseConnectionIOHandle*>(socket.get());
  ASSERT_NE(reverse_handle, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  uint64_t retry_timeout =
      ReverseConnectionUtility::addJitter(5000, 15, extension_->randomGenerator());
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(retry_timeout), _));

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  reverse_handle->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                      Event::FileReadyType::Read);
}

// Draining an unknown connection key is a benign no-op: nothing is dropped and no immediate
// replacement dial is triggered.
TEST_F(ReverseConnectionIOHandleTest, MarkTunnelDrainingUnknownKeyIsNoOp) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());
  // An unknown key must not arm an immediate (0ms) replacement dial.
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _)).Times(0);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  io_handle_->markTunnelDrainingAndDialReplacement("203.0.113.9:9999", /*connection_id=*/0);
}

// Closing a connection key that is no longer tracked (e.g. it was already dropped when the tunnel
// began draining) does not crash; tracking cleanup is a no-op (access log may still emit).
TEST_F(ReverseConnectionIOHandleTest, OnDownstreamConnectionClosedUnknownKeyIsNoOp) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  io_handle_->onDownstreamConnectionClosed("203.0.113.9:9999", /*connection_id=*/0);
  EXPECT_TRUE(getHostToConnInfoMap().empty());
}

TEST_F(ReverseConnectionIOHandleTest, MarkTunnelDrainingEmitsConnectionDrainingAccessLog) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_draining");
        EXPECT_EQ(metadata.fields().at("host_address").string_value(), host);
        EXPECT_EQ(metadata.fields().at("upstream_cluster").string_value(), "remote-cluster");
        EXPECT_EQ(metadata.fields().at("connection_key").string_value(), connection_key);
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "42");
        EXPECT_EQ(metadata.fields().at("node_id").string_value(), "test-node");
        EXPECT_EQ(metadata.fields().at("cluster_id").string_value(), "test-cluster");
      });

  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _));
  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, /*connection_id=*/42);
}

TEST_F(ReverseConnectionIOHandleTest, OnDownstreamConnectionClosedAfterDrainStillEmitsClosed) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_draining");
      })
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_closed");
        EXPECT_EQ(metadata.fields().at("host_address").string_value(), "");
        EXPECT_EQ(metadata.fields().at("upstream_cluster").string_value(), "");
        EXPECT_EQ(metadata.fields().at("connection_key").string_value(), connection_key);
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "42");
      });

  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _));
  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, /*connection_id=*/42);
  io_handle_->onDownstreamConnectionClosed(connection_key, /*connection_id=*/42);
}

TEST_F(ReverseConnectionIOHandleTest, OnDownstreamConnectionClosedTrackedEmitsHostAndCluster) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_closed");
        EXPECT_EQ(metadata.fields().at("host_address").string_value(), host);
        EXPECT_EQ(metadata.fields().at("upstream_cluster").string_value(), "remote-cluster");
        EXPECT_EQ(metadata.fields().at("connection_key").string_value(), connection_key);
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "99");
      });

  io_handle_->onDownstreamConnectionClosed(connection_key, /*connection_id=*/99);
  EXPECT_EQ(getHostConnectionInfo(host).connection_keys.count(connection_key), 0);
}

// Accepted tunnels outlive the listener's close(), so their later close must still be attributed
// to the host and release its state gauge.
TEST_F(ReverseConnectionIOHandleTest, TunnelClosedAfterListenerCloseReleasesStateGauge) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "test-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);
  io_handle_->updateConnectionState(host, "test-cluster", connection_key,
                                    ReverseConnectionState::Connected);
  const std::string connected_gauge = "test_scope.reverse_connections.host.192.168.1.1.connected";
  ASSERT_EQ(extension_->getCrossWorkerStatMap()[connected_gauge], 1);

  io_handle_->close();
  io_handle_->onDownstreamConnectionClosed(connection_key, /*connection_id=*/99);

  EXPECT_EQ(extension_->getCrossWorkerStatMap()[connected_gauge], 0)
      << "a tunnel closing after the listener's close() must still decrement its state gauge";
}

TEST_F(ReverseConnectionIOHandleTest, ChildMarkTunnelDrainingForwardsKeyAndId) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  auto* mock_io_handle_raw = mock_io_handle.get();
  EXPECT_CALL(*mock_io_handle_raw, fdDoNotUse()).WillRepeatedly(Return(42));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_raw));
  mock_socket->io_handle_ = std::move(mock_io_handle);
  auto child = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::unique_ptr<Network::ConnectionSocket>(mock_socket.release()), io_handle_.get(),
      connection_key, /*connection_id=*/77);

  // The child's destructor emits a connection_closed event after the drain, so allow extra logs.
  EXPECT_CALL(*access_log, log(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        const auto& metadata =
            stream_info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_draining");
        EXPECT_EQ(metadata.fields().at("connection_key").string_value(), connection_key);
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "77");
      })
      .RetiresOnSaturation();
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _));

  child->markTunnelDrainingAndDialReplacement();
  EXPECT_EQ(getHostConnectionInfo(host).connection_keys.count(connection_key), 0);
}

TEST_F(ReverseConnectionIOHandleTest, ChildMarkTunnelDrainingAfterDetachIsNoOp) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto access_log = std::make_shared<NiceMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});

  const std::string connection_key = "192.168.1.1:12345";
  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  auto* mock_io_handle_raw = mock_io_handle.get();
  EXPECT_CALL(*mock_io_handle_raw, fdDoNotUse()).WillRepeatedly(Return(42));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_raw));
  mock_socket->io_handle_ = std::move(mock_io_handle);
  auto child = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::unique_ptr<Network::ConnectionSocket>(mock_socket.release()), io_handle_.get(),
      connection_key, /*connection_id=*/77);

  EXPECT_CALL(*access_log, log(_, _)).Times(0);
  EXPECT_TRUE(child->canInitiateConnections());
  io_handle_.reset();
  EXPECT_FALSE(child->canInitiateConnections());
  child->markTunnelDrainingAndDialReplacement();
}

// Listener stop must destroy the retry timer and block replacement dials.
TEST_F(ReverseConnectionIOHandleTest, ResetFileEventsStopsReplacementDialOnListenerStop) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillOnce(Return(mock_timer))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  // Set expectations before resetFileEvents() destroys the timer.
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(0), _)).Times(0);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);

  // Simulate worker-thread listener teardown.
  EXPECT_LOG_CONTAINS(
      "info",
      "reverse_tunnel: stopping tunnel initiation for source node 'test-node' and cluster "
      "'test-cluster'",
      io_handle_->resetFileEvents());

  // Drop tracking without dialing a replacement.
  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, 10);

  EXPECT_EQ(getHostConnectionInfo(host).connection_keys.count(connection_key), 0);
}

// Listener stop must shut down in-flight handshake wrappers on the worker. close() is expected
// once, from RCConnectionWrapper::shutdown() (not a second time from resetFileEvents()).
TEST_F(ReverseConnectionIOHandleTest, ResetFileEventsShutsDownHandshakeWrappers) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  auto mock_connection = setupMockConnection();
  EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(42));

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");
  addWrapperToHostMap(wrapper.get(), "192.168.1.1");
  pushConnectionWrapper(std::move(wrapper));
  ASSERT_EQ(getConnectionWrappers().size(), 1);

  const size_t deferred_before = dispatcher_.to_delete_.size();
  io_handle_->resetFileEvents();

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  // shutdown() deferred-deletes the connection; resetFileEvents() deferred-deletes the wrapper.
  EXPECT_EQ(dispatcher_.to_delete_.size(), deferred_before + 2);
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainKeepsInitiatingWhenGuardDisabled) {
  setListenerDrainGuard(false);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new StrictMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(timer));
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);
  io_handle_->updateConnectionState(host, "remote-cluster", connection_key,
                                    ReverseConnectionState::Connected);

  io_handle_->onListenerDrain();
  EXPECT_FALSE(timer_destroyed);
  EXPECT_TRUE(io_handle_->canInitiateConnections());
  EXPECT_TRUE(listenerWantRead());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_keys.contains(connection_key));

  // The existing peer-GOAWAY path can still request a replacement during an admin drain.
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(0), _));
  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, 42);
  EXPECT_FALSE(getHostConnectionInfo(host).connection_keys.contains(connection_key));

  // Actual listener teardown must still stop initiation with the new behavior disabled.
  io_handle_->resetFileEvents();
  EXPECT_TRUE(timer_destroyed);
  EXPECT_FALSE(io_handle_->canInitiateConnections());
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainStopsReplacementDialsBeforeListenerStops) {
  setListenerDrainGuard(true);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto* timer = new StrictMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(timer));
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);
  io_handle_->updateConnectionState(host, "remote-cluster", connection_key,
                                    ReverseConnectionState::Connected);
  const std::string host_connected_gauge =
      "test_scope.reverse_connections.host.192.168.1.1.connected";
  const std::string cluster_connected_gauge =
      "test_scope.reverse_connections.cluster.remote-cluster.connected";
  ASSERT_EQ(getHostConnectionInfo(host).connection_states.at(connection_key),
            ReverseConnectionState::Connected);
  auto stats = extension_->getCrossWorkerStatMap();
  ASSERT_EQ(stats[host_connected_gauge], 1);
  ASSERT_EQ(stats[cluster_connected_gauge], 1);

  auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto child_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  auto* child_io_handle_raw = child_io_handle.get();
  EXPECT_CALL(*child_io_handle_raw, fdDoNotUse()).WillRepeatedly(Return(42));
  EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*child_io_handle_raw));
  socket->io_handle_ = std::move(child_io_handle);
  auto child = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket), io_handle_.get(), connection_key, 42);
  EXPECT_FALSE(child->listenerStopped());
  EXPECT_TRUE(child->canInitiateConnections());

  // Whole-listener drain reaches the parent directly and leaves accepted sockets alone.
  EXPECT_CALL(*child_io_handle_raw, close()).Times(0);
  Network::IoHandle& listener_io_handle = *io_handle_;
  EXPECT_LOG_CONTAINS_N_TIMES(
      "info",
      "reverse_tunnel: stopping tunnel initiation for source node 'test-node' and cluster "
      "'test-cluster'",
      1, {
        listener_io_handle.onListenerDrain();
        listener_io_handle.onListenerDrain();
      });
  EXPECT_TRUE(listenerWantRead());
  EXPECT_FALSE(child->listenerStopped());
  EXPECT_FALSE(child->canInitiateConnections());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_keys.contains(connection_key));
  EXPECT_EQ(getHostConnectionInfo(host).connection_states.at(connection_key),
            ReverseConnectionState::Connected);
  stats = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stats[host_connected_gauge], 1);
  EXPECT_EQ(stats[cluster_connected_gauge], 1);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  child->markTunnelDrainingAndDialReplacement();
  maintainReverseConnections();
  EXPECT_FALSE(getHostConnectionInfo(host).connection_keys.contains(connection_key));
  EXPECT_FALSE(getHostConnectionInfo(host).connection_states.contains(connection_key));
  stats = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stats[host_connected_gauge], 0);
  EXPECT_EQ(stats[cluster_connected_gauge], 0);
  // A runtime rollback affects future drain decisions; it cannot restart a drained listener.
  setListenerDrainGuard(false);
  EXPECT_FALSE(child->canInitiateConnections());
  maintainReverseConnections();
  EXPECT_LOG_NOT_CONTAINS("info", "stopping tunnel initiation",
                          listener_io_handle.onListenerDrain());

  // Listener teardown is distinct from admin drain even when initiation has already stopped.
  EXPECT_FALSE(child->listenerStopped());
  io_handle_->resetFileEvents();
  EXPECT_TRUE(child->listenerStopped());
  testing::Mock::VerifyAndClearExpectations(child_io_handle_raw);
}

TEST_F(ReverseConnectionIOHandleTest, IdleDrainCheckLeavesRetryTimerUntilMaintenance) {
  setListenerDrainGuard(false);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new StrictMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(timer));
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto child_io_handle = std::make_unique<StrictMock<Network::MockIoHandle>>();
  auto* child_io_handle_raw = child_io_handle.get();
  EXPECT_CALL(*child_io_handle_raw, fdDoNotUse()).WillOnce(Return(42));
  EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*child_io_handle_raw));
  EXPECT_CALL(*child_io_handle_raw, close()).Times(0);
  socket->io_handle_ = std::move(child_io_handle);
  auto child = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket), io_handle_.get(), "192.168.1.1:12345", 42);
  io_handle_->onListenerDrain();
  EXPECT_TRUE(child->canInitiateConnections());
  EXPECT_FALSE(timer_destroyed);

  setListenerDrainGuard(true);
  EXPECT_FALSE(child->canInitiateConnections());
  EXPECT_FALSE(timer_destroyed);
  EXPECT_FALSE(child->listenerStopped());

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  maintainReverseConnections();
  EXPECT_TRUE(timer_destroyed);
  setListenerDrainGuard(false);
  EXPECT_FALSE(child->canInitiateConnections());
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainStopsMaintenanceAfterGuardEnabled) {
  setListenerDrainGuard(false);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new StrictMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  Event::TimerCb timer_cb;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([&](Event::TimerCb cb) {
    timer_cb = std::move(cb);
    return timer;
  });
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  io_handle_->onListenerDrain();
  EXPECT_FALSE(timer_destroyed);
  setListenerDrainGuard(true);
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  timer_cb();
  EXPECT_TRUE(timer_destroyed);
  EXPECT_FALSE(io_handle_->canInitiateConnections());

  setListenerDrainGuard(false);
  maintainReverseConnections();
  EXPECT_FALSE(io_handle_->canInitiateConnections());
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainStopsReplacementAfterGuardEnabled) {
  setListenerDrainGuard(false);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new StrictMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(timer));
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);
  io_handle_->updateConnectionState(host, "remote-cluster", connection_key,
                                    ReverseConnectionState::Connected);

  io_handle_->onListenerDrain();
  EXPECT_FALSE(timer_destroyed);
  setListenerDrainGuard(true);
  io_handle_->markTunnelDrainingAndDialReplacement(connection_key, 42);
  EXPECT_TRUE(timer_destroyed);
  EXPECT_TRUE(getHostConnectionInfo(host).connection_keys.empty());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_states.empty());

  setListenerDrainGuard(false);
  EXPECT_FALSE(io_handle_->canInitiateConnections());
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  maintainReverseConnections();
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainStopsPendingWorkWithoutAcceptedConnections) {
  setListenerDrainGuard(true);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new NiceMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillOnce(Return(timer))
      .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  auto connection = std::make_unique<StrictMock<Network::MockClientConnection>>();
  const std::string host = "192.168.1.1";
  const std::string connection_key = "192.168.1.1:12345";
  connection->stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>(host, 12345));
  EXPECT_CALL(*connection, id()).WillOnce(Return(42));
  addHostConnectionInfo(host, "remote-cluster", 1);
  getMutableHostConnectionInfo(host).connection_keys.insert(connection_key);
  io_handle_->updateConnectionState(host, "remote-cluster", connection_key,
                                    ReverseConnectionState::Connected);
  EXPECT_CALL(*connection, close(Network::ConnectionCloseType::NoFlush));
  EXPECT_CALL(*connection, state()).WillOnce(Return(Network::Connection::State::Open));
  addConnectionToEstablishedQueue(std::move(connection),
                                  std::make_unique<Buffer::OwnedImpl>("coalesced bytes"),
                                  connection_key);

  // A queued connection can close before handoff. Retire it without closing it again.
  auto closed_connection = std::make_unique<StrictMock<Network::MockClientConnection>>();
  EXPECT_CALL(*closed_connection, id()).WillOnce(Return(44));
  EXPECT_CALL(*closed_connection, state()).WillOnce(Return(Network::Connection::State::Closed));
  addConnectionToEstablishedQueue(std::move(closed_connection));
  addConnectionToEstablishedQueue(nullptr);

  auto pending = setupMockConnection();
  const std::string pending_key = "192.168.1.1:12346";
  pending->stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>(host, 12346));
  io_handle_->updateConnectionState(host, "remote-cluster", pending_key,
                                    ReverseConnectionState::Connecting);
  EXPECT_CALL(*pending, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*pending, close(Network::ConnectionCloseType::NoFlush));
  EXPECT_CALL(*pending, id()).WillRepeatedly(Return(43));
  auto host_description = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(
      *io_handle_, std::move(pending), host_description, "remote-cluster", "test-conn-id");
  addWrapperToHostMap(wrapper.get(), host);
  pushConnectionWrapper(std::move(wrapper));

  EXPECT_EQ(getHostConnectionInfo(host).connecting_count, 1);
  auto stats = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stats["test_scope.reverse_connections.host.192.168.1.1.connecting"], 1);
  EXPECT_EQ(stats["test_scope.reverse_connections.cluster.remote-cluster.connecting"], 1);

  auto access_log = std::make_shared<StrictMock<AccessLog::MockInstance>>();
  extension_->setTestOnlyAccessLogs({access_log});
  EXPECT_CALL(*access_log, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& info) {
        const auto& metadata =
            info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_closed");
        EXPECT_EQ(metadata.fields().at("host_address").string_value(), host);
        EXPECT_EQ(metadata.fields().at("upstream_cluster").string_value(), "remote-cluster");
        EXPECT_EQ(metadata.fields().at("connection_key").string_value(), connection_key);
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "42");
      })
      .WillOnce([](const Formatter::Context&, const StreamInfo::StreamInfo& info) {
        const auto& metadata =
            info.dynamicMetadata().filter_metadata().at("envoy.reverse_tunnel.initiator");
        EXPECT_EQ(metadata.fields().at("event").string_value(), "connection_closed");
        EXPECT_EQ(metadata.fields().at("connection_id").string_value(), "44");
      });

  const size_t deferred_before = dispatcher_.to_delete_.size();
  // No downstream child or HCM exists. The listener hook must still cancel the retry timer,
  // incomplete handshakes and completed handshakes waiting for accept().
  Network::IoHandle& listener_io_handle = *io_handle_;
  listener_io_handle.onListenerDrain();
  EXPECT_TRUE(timer_destroyed);
  EXPECT_TRUE(listenerWantRead());
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_keys.empty());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_states.empty());
  EXPECT_EQ(getHostConnectionInfo(host).connecting_count, 0);
  stats = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stats["test_scope.reverse_connections.host.192.168.1.1.connecting"], 0);
  EXPECT_EQ(stats["test_scope.reverse_connections.cluster.remote-cluster.connecting"], 0);
  EXPECT_EQ(stats["test_scope.reverse_connections.host.192.168.1.1.connected"], 0);
  EXPECT_EQ(dispatcher_.to_delete_.size(), deferred_before + 4);
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  maintainReverseConnections();
  listener_io_handle.onListenerDrain();
  // Listener teardown after drain must not close the same connection a second time.
  io_handle_->resetFileEvents();
  EXPECT_EQ(dispatcher_.to_delete_.size(), deferred_before + 4);
}

TEST_F(ReverseConnectionIOHandleTest, ListenerDrainRejectsHandshakeHandoffAfterGuardEnabled) {
  setListenerDrainGuard(false);
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());
  bool timer_destroyed = false;
  auto* timer = new StrictMock<Event::MockTimer>();
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(timer));
  EXPECT_CALL(*timer, enableTimer(_, _));
  io_handle_->initializeFileEvent(
      dispatcher_, [](uint32_t) { return absl::OkStatus(); }, Event::FileTriggerType::Level,
      Event::FileReadyType::Read);

  const std::string host = "192.168.1.1";
  addHostConnectionInfo(host, "remote-cluster", 2);
  bool handoff_complete = false;
  auto add_handshake = [&](uint32_t port) {
    auto connection = setupMockConnection();
    auto local_address = std::make_shared<Network::Address::Ipv4Instance>(host, port);
    connection->stream_info_.downstream_connection_info_provider_->setLocalAddress(local_address);
    EXPECT_CALL(*connection, id()).WillRepeatedly(Return(port));
    EXPECT_CALL(*connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
    EXPECT_CALL(*connection, close(Network::ConnectionCloseType::NoFlush)).WillOnce([&]() {
      EXPECT_TRUE(handoff_complete);
    });
    const std::string conn_key = fmt::format("test-conn-id-{}", port);
    io_handle_->updateConnectionState(host, "remote-cluster", conn_key,
                                      ReverseConnectionState::Connecting);
    auto wrapper = std::make_unique<RCConnectionWrapper>(
        *io_handle_, std::move(connection),
        std::make_shared<NiceMock<Upstream::MockHostDescription>>(), "remote-cluster", conn_key);
    auto* wrapper_ptr = wrapper.get();
    addWrapperToHostMap(wrapper_ptr, host);
    pushConnectionWrapper(std::move(wrapper));
    return wrapper_ptr;
  };
  auto* completed = add_handshake(12345);
  add_handshake(12346);

  io_handle_->onListenerDrain();
  EXPECT_FALSE(timer_destroyed);
  ASSERT_EQ(getConnectionWrappers().size(), 2);
  setListenerDrainGuard(true);

  // Handshake callbacks must finish without synchronously destroying their codec. The accept
  // boundary observes the opt-in, rejects the completed tunnel and cancels the remaining handshake.
  io_handle_->onConnectionDone(std::string(completed->reverseConnectionId()),
                               HandshakeOutcome::success(), completed, false);
  handoff_complete = true;
  ASSERT_EQ(getEstablishedConnectionsSize(), 1);
  ASSERT_EQ(getConnectionWrappers().size(), 1);
  sockaddr_storage addr{};
  socklen_t addrlen = sizeof(addr);
  EXPECT_EQ(io_handle_->accept(reinterpret_cast<sockaddr*>(&addr), &addrlen), nullptr);
  EXPECT_TRUE(timer_destroyed);
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_keys.empty());
  EXPECT_TRUE(getHostConnectionInfo(host).connection_states.empty());
  EXPECT_EQ(getHostConnectionInfo(host).connecting_count, 0);

  setListenerDrainGuard(false);
  EXPECT_FALSE(io_handle_->canInitiateConnections());
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);
  maintainReverseConnections();
}

TEST_F(ReverseConnectionIOHandleTest, TunnelSetupTimeRecordsSampleOnCapacity) {
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData conn_data;
  conn_data.connection_ = mock_connection.get();
  conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  ASSERT_EQ(getConnectionWrappers().size(), 1);
  EXPECT_TRUE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_NE(getHostConnectionInfo("192.168.1.1").setup_time_span, nullptr);
  EXPECT_THAT(setupTimeSamples(), testing::IsEmpty())
      << "no sample must be taken before the host reaches capacity";

  // Elapse a known amount of simulated time so the recorded sample is exact rather than 0ms.
  constexpr std::chrono::milliseconds setup_latency{250};
  simTime().advanceTimeWait(setup_latency);

  RCConnectionWrapper* wrapper = getConnectionWrappers()[0].get();
  io_handle_->onConnectionDone(std::string(wrapper->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper, false);

  EXPECT_FALSE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").setup_time_span, nullptr);
  EXPECT_THAT(setupTimeSamples(), testing::ElementsAre(setup_latency.count()))
      << "reaching capacity must record exactly one setup-time sample";
}

TEST_F(ReverseConnectionIOHandleTest, TunnelSetupTimeWaitsForFullCapacity) {
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData conn_data;
  conn_data.connection_ = mock_connection.get();
  conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  ASSERT_EQ(getConnectionWrappers().size(), 1);

  RCConnectionWrapper* wrapper = getConnectionWrappers()[0].get();
  io_handle_->onConnectionDone(std::string(wrapper->reverseConnectionId()),
                               HandshakeOutcome::success(), wrapper, false);
  EXPECT_TRUE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_NE(getHostConnectionInfo("192.168.1.1").setup_time_span, nullptr);
  EXPECT_THAT(setupTimeSamples(), testing::IsEmpty())
      << "the first of two tunnels must not record a setup-time sample";

  auto mock_connection2 = setupMockConnection();
  auto local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 22222);
  auto remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto provider = std::make_unique<Network::ConnectionInfoSetterImpl>(local, remote);
  EXPECT_CALL(*mock_connection2, connectionInfoProvider())
      .WillRepeatedly(
          [&provider]() -> const Network::ConnectionInfoProvider& { return *provider; });

  auto wrapper2 = std::make_unique<RCConnectionWrapper>(
      *io_handle_, std::move(mock_connection2), mock_host, "test-cluster", "test-conn-id-2");
  RCConnectionWrapper* wrapper2_ptr = wrapper2.get();
  addWrapperToHostMap(wrapper2_ptr, "192.168.1.1");
  pushConnectionWrapper(std::move(wrapper2));
  io_handle_->onConnectionDone("test-conn-id-2", HandshakeOutcome::success(), wrapper2_ptr, false);

  EXPECT_FALSE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").setup_time_span, nullptr);
  EXPECT_EQ(setupTimeSamples().size(), 1)
      << "reaching full capacity must record exactly one sample for the whole episode";
}

TEST_F(ReverseConnectionIOHandleTest, TunnelSetupTimeEpisodeNotRestartedOnRetry) {
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 2);

  auto dial_once = [&]() {
    auto mock_connection = setupMockConnection();
    Upstream::MockHost::MockCreateConnectionData conn_data;
    conn_data.connection_ = mock_connection.get();
    conn_data.host_description_ = mock_host;
    EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
    mock_connection.release();
    initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  };

  dial_once();
  const int64_t episode_stamp = *getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms;
  dial_once();
  EXPECT_EQ(*getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms, episode_stamp);
  EXPECT_EQ(getConnectionWrappers().size(), 2);
}

TEST_F(ReverseConnectionIOHandleTest, TunnelSetupTimeIncludesFailedAttemptBeforeRetry) {
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto dial_once = [&](std::unique_ptr<NiceMock<Network::MockClientConnection>>&& mock_connection) {
    const size_t wrappers_before = getConnectionWrappers().size();
    const bool expect_wrapper = mock_connection != nullptr;
    Upstream::MockHost::MockCreateConnectionData conn_data;
    conn_data.connection_ = mock_connection.get();
    conn_data.host_description_ = mock_host;
    EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
    mock_connection.release();
    initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
    EXPECT_EQ(getConnectionWrappers().size(), wrappers_before + (expect_wrapper ? 1 : 0));
  };

  dial_once(setupMockConnection());
  ASSERT_EQ(getConnectionWrappers().size(), 1);
  const int64_t episode_stamp = *getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms;
  auto* const setup_span = getHostConnectionInfo("192.168.1.1").setup_time_span.get();

  constexpr std::chrono::milliseconds failed_attempt_latency{100};
  simTime().advanceTimeWait(failed_attempt_latency);
  RCConnectionWrapper* failed_wrapper = getConnectionWrappers()[0].get();
  io_handle_->onConnectionDone(std::string(failed_wrapper->reverseConnectionId()),
                               HandshakeOutcome::failure("connection timeout"), failed_wrapper,
                               true);

  EXPECT_TRUE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_EQ(*getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms, episode_stamp);
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").setup_time_span.get(), setup_span);
  EXPECT_THAT(setupTimeSamples(), testing::IsEmpty())
      << "a failed attempt must keep the establishment episode open";
  EXPECT_THAT(getConnectionWrappers(), testing::IsEmpty());

  // Return a null connection to simulate a failed conn attempt.
  dial_once(nullptr);
  constexpr std::chrono::milliseconds failed_conn_attempt_latency{100};
  simTime().advanceTimeWait(failed_conn_attempt_latency);
  EXPECT_THAT(setupTimeSamples(), testing::IsEmpty())
      << "a failed attempt must keep the establishment episode open";
  EXPECT_THAT(getConnectionWrappers(), testing::IsEmpty());

  dial_once(setupMockConnection());
  ASSERT_EQ(getConnectionWrappers().size(), 1);
  EXPECT_EQ(*getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms, episode_stamp);

  constexpr std::chrono::milliseconds successful_attempt_latency{400};
  simTime().advanceTimeWait(successful_attempt_latency);
  RCConnectionWrapper* success_wrapper = getConnectionWrappers()[0].get();
  io_handle_->onConnectionDone(std::string(success_wrapper->reverseConnectionId()),
                               HandshakeOutcome::success(), success_wrapper, false);

  EXPECT_THAT(setupTimeSamples(),
              testing::ElementsAre((failed_attempt_latency + failed_conn_attempt_latency +
                                    successful_attempt_latency)
                                       .count()))
      << "the sample must cover the complete episode, including the failed attempt";
  EXPECT_FALSE(getHostConnectionInfo("192.168.1.1").episode_initiation_time_ms.has_value());
  EXPECT_EQ(getHostConnectionInfo("192.168.1.1").setup_time_span, nullptr);
}

// Once a host has dropped below its target connection count, the redial starts a fresh
// establishment episode: a new timestamp and a second histogram sample.
TEST_F(ReverseConnectionIOHandleTest, TunnelSetupTimeStartsNewEpisodeAfterCapacityDrops) {
  setupThreadLocalSlot();
  io_handle_ = createTestIOHandle(createDefaultTestConfig());

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Dials one tunnel and drives its handshake to success.
  auto complete_one_episode = [&](std::chrono::milliseconds setup_latency) {
    auto mock_connection = setupMockConnection();
    Upstream::MockHost::MockCreateConnectionData conn_data;
    conn_data.connection_ = mock_connection.get();
    conn_data.host_description_ = mock_host;
    EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
    mock_connection.release();

    initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
    ASSERT_EQ(getConnectionWrappers().size(), 1);
    simTime().advanceTimeWait(setup_latency);
    RCConnectionWrapper* wrapper = getConnectionWrappers()[0].get();
    io_handle_->onConnectionDone(std::string(wrapper->reverseConnectionId()),
                                 HandshakeOutcome::success(), wrapper, false);
  };

  constexpr std::chrono::milliseconds first_latency{100};
  complete_one_episode(first_latency);
  ASSERT_THAT(setupTimeSamples(), testing::ElementsAre(first_latency.count()));

  // Drop the established tunnel, leaving the host below its target count.
  ASSERT_EQ(getHostConnectionInfo("192.168.1.1").connection_keys.size(), 1);
  const std::string connection_key = *getHostConnectionInfo("192.168.1.1").connection_keys.begin();
  io_handle_->onDownstreamConnectionClosed(connection_key, /*connection_id=*/0);
  ASSERT_THAT(getHostConnectionInfo("192.168.1.1").connection_keys, testing::IsEmpty());

  constexpr std::chrono::milliseconds second_latency{400};
  complete_one_episode(second_latency);

  EXPECT_THAT(setupTimeSamples(),
              testing::ElementsAre(first_latency.count(), second_latency.count()))
      << "the redial must be timed as a new episode rather than reusing the first timestamp";
}

// Queued tunnels survive overload disable and are delivered when the listener re-enables.
TEST_F(ReverseConnectionIOHandleTest, EnableFileEventsReArmsQueuedTunnels) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_file_event = new NiceMock<Event::MockFileEvent>();
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, 0)).WillOnce(Return(mock_file_event));
  // initializeFileEvent -> enableFileEvents(Read) always calls setEnabled(0) (zero-mask).
  EXPECT_CALL(*mock_file_event, setEnabled(0)).Times(testing::AtLeast(1));

  Event::FileReadyCb listener_cb = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, listener_cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  EXPECT_TRUE(listenerWantRead());

  // Disable (overload manager): clear want-read, no activation while queue empty.
  {
    EXPECT_CALL(*mock_file_event, activate(_)).Times(0);
    io_handle_->enableFileEvents(0);
  }
  EXPECT_FALSE(listenerWantRead());

  // Handshake completes while disabled: queue grows, still no activation.
  {
    auto mock_connection = setupMockConnection();
    auto remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.100", 8080);
    auto local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);
    auto provider = std::make_shared<Network::ConnectionInfoSetterImpl>(local, remote);
    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [provider]() -> const Network::ConnectionInfoProvider& { return *provider; });
    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));
    EXPECT_CALL(*mock_file_event, activate(_)).Times(0);
    addConnectionToEstablishedQueue(std::move(mock_connection));
    maybePushConn();
  }
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);

  // Re-enable: must activate so the listener drains the queued tunnel.
  {
    EXPECT_CALL(*mock_file_event, activate(Event::FileReadyType::Read));
    io_handle_->enableFileEvents(Event::FileReadyType::Read);
  }
  EXPECT_TRUE(listenerWantRead());

  struct sockaddr_in addr;
  socklen_t addrlen = sizeof(addr);
  auto accepted = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
  EXPECT_NE(accepted, nullptr);
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
}

// Post-callback re-arm drains the queue when the listener accepts only one connection per event.
TEST_F(ReverseConnectionIOHandleTest, WrappedCallbackReArmsUntilQueueDrained) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_file_event = new NiceMock<Event::MockFileEvent>();
  Event::FileReadyCb wrapped_cb;
  EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, 0))
      .WillOnce([mock_file_event, &wrapped_cb](os_fd_t, Event::FileReadyCb cb,
                                               Event::FileTriggerType, uint32_t) {
        wrapped_cb = std::move(cb);
        return mock_file_event;
      });
  EXPECT_CALL(*mock_file_event, setEnabled(0)).Times(testing::AtLeast(1));

  // Listener accepts at most one connection per readiness event (cap = 1).
  Event::FileReadyCb listener_cb = [this](uint32_t) -> absl::Status {
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    auto accepted = io_handle_->accept(reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
    EXPECT_NE(accepted, nullptr);
    return absl::OkStatus();
  };
  io_handle_->initializeFileEvent(dispatcher_, listener_cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  auto enqueue = [this](uint16_t port) {
    auto mock_connection = setupMockConnection();
    auto remote = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.100", 8080);
    auto local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", port);
    auto provider = std::make_shared<Network::ConnectionInfoSetterImpl>(local, remote);
    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly(
            [provider]() -> const Network::ConnectionInfoProvider& { return *provider; });
    EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));
    addConnectionToEstablishedQueue(std::move(mock_connection));
  };
  enqueue(11111);
  enqueue(22222);
  EXPECT_EQ(getEstablishedConnectionsSize(), 2);

  // First readiness: accept one, then wrapper re-arms because the queue is still non-empty.
  {
    EXPECT_CALL(*mock_file_event, activate(Event::FileReadyType::Read));
    ASSERT_OK(wrapped_cb(Event::FileReadyType::Read));
  }
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);

  // Second readiness: accept the last one; wrapper does not re-arm on empty queue.
  {
    EXPECT_CALL(*mock_file_event, activate(_)).Times(0);
    ASSERT_OK(wrapped_cb(Event::FileReadyType::Read));
  }
  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
}

// The retry timer is the only thing that keeps dialing after the initial burst, so its callback
// must run a full maintenance cycle each time it fires.
TEST_F(ReverseConnectionIOHandleTest, RetryTimerCallbackRunsMaintenanceCycle) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // Capture the callback the handle registers so the timer can be fired deterministically.
  Event::TimerCb retry_timer_cb;
  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillOnce([&retry_timer_cb, mock_timer](Event::TimerCb cb) {
        retry_timer_cb = std::move(cb);
        return mock_timer;
      });

  // One lookup from the maintenance cycle inside initializeFileEvent, one from the timer firing.
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("remote-cluster"))
      .Times(2)
      .WillRepeatedly(Return(nullptr));

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);
  ASSERT_NE(retry_timer_cb, nullptr);

  retry_timer_cb();
}

// The thread-local registry is only populated once the worker has run its TLS initialization, so
// callers must be able to check availability before using the dispatcher.
TEST_F(ReverseConnectionIOHandleTest, ThreadLocalDispatcherAvailabilityTracksRegistry) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  EXPECT_FALSE(isThreadLocalDispatcherAvailable());

  setupThreadLocalSlot();
  EXPECT_TRUE(isThreadLocalDispatcherAvailable());
  EXPECT_EQ(&getThreadLocalDispatcher(), &dispatcher_);
}

// If the registry is missing but the handle has already been bound to a worker, fall back to the
// worker dispatcher instead of failing: the fallback keeps a misconfigured worker limping rather
// than taking the process down.
TEST_F(ReverseConnectionIOHandleTest, ThreadLocalDispatcherFallsBackToWorkerDispatcher) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  Event::FileReadyCb mock_callback = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, mock_callback, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  EXPECT_ENVOY_BUG(EXPECT_EQ(&getThreadLocalDispatcher(), &dispatcher_),
                   "Failed to get dispatcher from thread-local registry");
}

// With neither a registry nor a worker dispatcher there is no clock to attribute events to, which
// means the handle was used before it was bound to a worker: fail loudly instead of inventing time.
TEST_F(ReverseConnectionIOHandleTest, TimeSourceWithoutDispatcherIsFatal) {
  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  EXPECT_DEATH(getTimeSource(), "[Nn]o (valid )?time source available");
}

// A wrapper can report completion after its connection was already released (for example a close
// event racing the handshake teardown). The failure must still be recorded, using a synthetic key
// since the real connection key is no longer reachable.
TEST_F(ReverseConnectionIOHandleTest, OnConnectionDoneWithReleasedConnectionUsesFallbackKey) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto mock_connection = setupMockConnection();
  auto mock_host_description = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper =
      std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                            mock_host_description, "test-cluster", "test-conn-id");
  auto* wrapper_ptr = wrapper.get();
  pushConnectionWrapper(std::move(wrapper));
  addWrapperToHostMap(wrapper_ptr, "192.168.1.1");
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  // Drop the connection before reporting completion.
  wrapper_ptr->releaseConnection();
  ASSERT_EQ(wrapper_ptr->getConnection(), nullptr);

  io_handle_->onConnectionDone("test-conn-id", HandshakeOutcome::failure("connection reset"),
                               wrapper_ptr, true);

  EXPECT_EQ(getConnWrapperToHostMap().size(), 0);
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.failed"], 1);
  EXPECT_EQ(stat_map["test_scope.reverse_connections.cluster.test-cluster.failed"], 1);
}

// duplicate() returns a fresh, unstarted reverse connection handle over its own fd rather than a
// raw fd dup, so every worker and LDS update stands up its own dial loop.
TEST_F(ReverseConnectionIOHandleTest, DuplicateReturnsFreshHandle) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto dup = io_handle_->duplicate();
  ASSERT_NE(dup, nullptr);
  auto* dup_handle = dynamic_cast<ReverseConnectionIOHandle*>(dup.get());
  ASSERT_NE(dup_handle, nullptr);
  EXPECT_TRUE(SOCKET_VALID(dup_handle->fdDoNotUse()));
  EXPECT_NE(dup_handle->fdDoNotUse(), io_handle_->fdDoNotUse());
}

// resetFileEvents() closes tunnels still queued for accept() on the worker that owns them, so the
// main-thread destructor does not close worker-owned connections off thread.
TEST_F(ReverseConnectionIOHandleTest, ResetFileEventsDrainsEstablishedQueue) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(mock_timer));
  EXPECT_CALL(*mock_timer, enableTimer(_, _)).Times(testing::AnyNumber());
  Event::FileReadyCb cb = [](uint32_t) -> absl::Status { return absl::OkStatus(); };
  io_handle_->initializeFileEvent(dispatcher_, cb, Event::FileTriggerType::Level,
                                  Event::FileReadyType::Read);

  auto open_conn = getDeletableConn();
  EXPECT_CALL(*open_conn, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*open_conn, close(Network::ConnectionCloseType::NoFlush));
  addConnectionToEstablishedQueue(std::move(open_conn));
  ASSERT_EQ(getEstablishedConnectionsSize(), 1);

  io_handle_->resetFileEvents();

  EXPECT_EQ(getEstablishedConnectionsSize(), 0);
}

// An EnvoyInternal remote cluster address is rejected before dialing, since the user-space I/O
// handle cannot be duplicated for the accepted tunnel. The rejection happens before any cluster
// lookup and moves the host into the CannotConnect state.
TEST_F(ReverseConnectionIOHandleTest, InitiateRejectsEnvoyInternalHost) {
  setupThreadLocalSlot();

  auto config = createDefaultTestConfig();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  // The host is rejected before the cluster is ever resolved.
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).Times(0);

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
  auto internal_address =
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener", "endpoint_id");
  EXPECT_CALL(*mock_host, address()).WillRepeatedly(Return(internal_address));

  initiateOneReverseConnection("test-cluster", "envoy://internal_listener", mock_host);
  EXPECT_TRUE(getConnectionWrappers().empty());

  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(
      stat_map["test_scope.reverse_connections.host.envoy://internal_listener.cannot_connect"], 1);
}

// A synchronous handshake failure inside connect() removes the wrapper and decrements
// connecting_count back to 0.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionSyncFailureClearsConnecting) {
  setupThreadLocalSlot();

  class SyncFailHandshake : public InitiatorHandshake {
  public:
    explicit SyncFailHandshake(InitiatorHandshakeCallbacks& callbacks) : callbacks_(callbacks) {}
    void start(std::optional<int64_t>) override {
      callbacks_.onHandshakeDone(HandshakeOutcome::failure("sync failure"), std::nullopt);
    }
    void onData(Buffer::Instance&) override {}
    void cancel() override {}
    Buffer::InstancePtr takeResidual() override { return nullptr; }

  private:
    InitiatorHandshakeCallbacks& callbacks_;
  };
  class SyncFailConfigurator : public InitiatorHandshakeConfigurator {
  public:
    std::unique_ptr<InitiatorHandshake>
    createHandshake(InitiatorHandshakeCallbacks& callbacks) const override {
      return std::make_unique<SyncFailHandshake>(callbacks);
    }
  };

  auto config = createDefaultTestConfig();
  config.handshake_configurator = std::make_shared<SyncFailConfigurator>();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData conn_data;
  conn_data.connection_ = mock_connection.get();
  conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  const auto& host_info = getHostConnectionInfo("192.168.1.1");
  EXPECT_EQ(host_info.connecting_count, 0);
  EXPECT_TRUE(host_info.connection_keys.empty());
  EXPECT_EQ(host_info.failure_count, 1);
}

// A synchronous handshake success inside connect() removes the wrapper and records the
// established tunnel.
TEST_F(ReverseConnectionIOHandleTest, InitiateOneReverseConnectionSyncSuccessRecordsTunnel) {
  setupThreadLocalSlot();

  class SyncSuccessHandshake : public InitiatorHandshake {
  public:
    explicit SyncSuccessHandshake(InitiatorHandshakeCallbacks& callbacks) : callbacks_(callbacks) {}
    void start(std::optional<int64_t>) override {
      callbacks_.onHandshakeDone(HandshakeOutcome::success(), std::nullopt);
    }
    void onData(Buffer::Instance&) override {}
    void cancel() override {}
    Buffer::InstancePtr takeResidual() override { return nullptr; }

  private:
    InitiatorHandshakeCallbacks& callbacks_;
  };
  class SyncSuccessConfigurator : public InitiatorHandshakeConfigurator {
  public:
    std::unique_ptr<InitiatorHandshake>
    createHandshake(InitiatorHandshakeCallbacks& callbacks) const override {
      return std::make_unique<SyncSuccessHandshake>(callbacks);
    }
  };

  auto config = createDefaultTestConfig();
  config.handshake_configurator = std::make_shared<SyncSuccessConfigurator>();
  io_handle_ = createTestIOHandle(config);
  ASSERT_NE(io_handle_, nullptr);

  auto mock_thread_local_cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
      .WillRepeatedly(Return(mock_thread_local_cluster.get()));
  auto mock_priority_set = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
  EXPECT_CALL(*mock_thread_local_cluster, prioritySet())
      .WillRepeatedly(ReturnRef(*mock_priority_set));
  auto host_map = std::make_shared<Upstream::HostMap>();
  auto mock_host = createMockHost("192.168.1.1");
  (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(mock_host);
  EXPECT_CALL(*mock_priority_set, crossPriorityHostMap())
      .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));

  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData conn_data;
  conn_data.connection_ = mock_connection.get();
  conn_data.host_description_ = mock_host;
  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(conn_data));
  mock_connection.release();

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  EXPECT_EQ(getEstablishedConnectionsSize(), 1);
  const auto& host_info = getHostConnectionInfo("192.168.1.1");
  EXPECT_EQ(host_info.connecting_count, 0);
  EXPECT_EQ(host_info.connection_keys.size(), 1);
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
