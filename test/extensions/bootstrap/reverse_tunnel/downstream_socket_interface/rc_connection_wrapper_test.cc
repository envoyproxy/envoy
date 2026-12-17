#include <sys/socket.h>

#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/rc_connection_wrapper.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_address.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_initiator.h"

#include "test/common/formatter/command_extension.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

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

// RCConnectionWrapper Tests.

std::unique_ptr<NiceMock<Network::MockClientConnection>>
getDeletableConn(Event::Dispatcher& dispatcher) {
  auto mock_connection = std::make_unique<NiceMock<Network::MockClientConnection>>();
  EXPECT_CALL(*mock_connection, dispatcher()).WillRepeatedly(ReturnRef(dispatcher));
  // shutdown() calls getSocket() before close(); the mock has no default for a reference return.
  static Network::ConnectionSocketPtr empty_socket;
  EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(empty_socket));

  return mock_connection;
}

// Builds one handshake header; an empty command_parsers list yields a literal value.
HandshakeHeader
makeHandshakeHeader(absl::string_view key, absl::string_view value,
                    envoy::config::core::v3::HeaderValueOption::HeaderAppendAction action =
                        envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD,
                    Formatter::CommandParserPtrVector command_parsers = {}) {
  return HandshakeHeader{Http::LowerCaseString(std::string(key)), action,
                         Formatter::FormatterImpl::create(value, true, command_parsers).value()};
}

class RCConnectionWrapperTest : public Event::TestUsingSimulatedTime, public testing::Test {
protected:
  void SetUp() override {
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));
    EXPECT_CALL(thread_local_, dispatcher()).WillRepeatedly(ReturnRef(dispatcher_));
    // connect() arms a handshake deadline timer, so hand out a no-op timer unless a test installs
    // its own via the MockTimer(&dispatcher_) pattern.
    ON_CALL(dispatcher_, createTimer_(_)).WillByDefault([](Event::TimerCb) -> Event::Timer* {
      return new NiceMock<Event::MockTimer>();
    });
    // Set stat prefix to "reverse_connections" for tests.
    config_.set_stat_prefix("reverse_connections");
    // Enable detailed stats for tests that need per-node/cluster stats.
    config_.set_enable_detailed_stats(true);
    extension_ = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);
    setupThreadLocalSlot();
    io_handle_ = createTestIOHandle(createDefaultTestConfig());
  }

  void TearDown() override {
    io_handle_.reset();
    extension_.reset();
    while (!dispatcher_.to_delete_.empty()) {
      dispatcher_.to_delete_.pop_front();
    }
  }

  void setupThreadLocalSlot() {
    thread_local_registry_ =
        std::make_shared<DownstreamSocketThreadLocal>(dispatcher_, *stats_scope_);
    tls_slot_ = ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(thread_local_);
    thread_local_.setDispatcher(&dispatcher_);
    tls_slot_->set([registry = thread_local_registry_](Event::Dispatcher&) { return registry; });
    extension_->setTestOnlyTLSRegistry(std::move(tls_slot_));
  }

  ReverseConnectionSocketConfig createDefaultTestConfig() {
    ReverseConnectionSocketConfig config;
    config.src_cluster_id = "test-cluster";
    config.src_node_id = "test-node";
    config.enable_circuit_breaker = true;
    config.remote_clusters.push_back(RemoteClusterConnectionConfig("remote-cluster", 2));
    return config;
  }

  // The extension builds the handshake factory from its HTTP/1 framing; mirror that here.
  std::unique_ptr<ReverseConnectionIOHandle>
  createTestIOHandle(ReverseConnectionSocketConfig config, Http1InitiatorFraming framing = {}) {
    config.handshake_configurator =
        std::make_shared<Http1HandshakeConfigurator>(std::move(framing));
    return std::make_unique<ReverseConnectionIOHandle>(-1, // dummy fd
                                                       config, cluster_manager_, *extension_,
                                                       *stats_scope_);
  }

  // Connection Management Helpers.

  void initiateOneReverseConnection(const std::string& cluster_name,
                                    const std::string& host_address,
                                    Upstream::HostConstSharedPtr host) {
    io_handle_->initiateOneReverseConnection(cluster_name, host_address, host);
  }

  // Data Access Helpers.

  const std::vector<std::unique_ptr<RCConnectionWrapper>>& getConnectionWrappers() const {
    return io_handle_->connection_wrappers_;
  }

  const absl::flat_hash_map<RCConnectionWrapper*, std::string>& getConnWrapperToHostMap() const {
    return io_handle_->conn_wrapper_to_host_map_;
  }

  void addWrapperToHostMap(RCConnectionWrapper* wrapper, const std::string& host_address) {
    io_handle_->conn_wrapper_to_host_map_[wrapper] = host_address;
  }

  void pushConnectionWrapper(std::unique_ptr<RCConnectionWrapper> wrapper) {
    io_handle_->connection_wrappers_.push_back(std::move(wrapper));
  }

  // Dials one tunnel to 192.168.1.1 through the io handle and returns the read filter the wrapper
  // installed, so tests drive the real handshake with response bytes.
  Network::ReadFilterSharedPtr dialOneTunnel() {
    dial_cluster_ = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
    EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test-cluster"))
        .WillRepeatedly(Return(dial_cluster_.get()));
    dial_priority_set_ = std::make_shared<NiceMock<Upstream::MockPrioritySet>>();
    EXPECT_CALL(*dial_cluster_, prioritySet()).WillRepeatedly(ReturnRef(*dial_priority_set_));
    auto host_map = std::make_shared<Upstream::HostMap>();
    dial_host_ = createMockHost("192.168.1.1");
    (*host_map)["192.168.1.1"] = std::const_pointer_cast<Upstream::Host>(dial_host_);
    EXPECT_CALL(*dial_priority_set_, crossPriorityHostMap())
        .WillRepeatedly(Return(std::make_shared<Upstream::FlatHostLookupMap>(host_map)));
    addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

    auto connection = setupMockConnection();
    Network::ReadFilterSharedPtr read_filter;
    ON_CALL(*connection, addReadFilter(_))
        .WillByDefault(
            [&read_filter](Network::ReadFilterSharedPtr filter) { read_filter = filter; });
    Upstream::MockHost::MockCreateConnectionData conn_data;
    conn_data.connection_ = connection.get();
    conn_data.host_description_ = dial_host_;
    EXPECT_CALL(*dial_cluster_, tcpConn_(_)).WillOnce(Return(conn_data));
    connection.release();

    initiateOneReverseConnection("test-cluster", "192.168.1.1", dial_host_);
    EXPECT_NE(read_filter, nullptr);
    return read_filter;
  }

  // Feeds response bytes through the wrapper's read filter.
  static void feed(const Network::ReadFilterSharedPtr& read_filter, absl::string_view bytes) {
    Buffer::OwnedImpl buffer(bytes);
    read_filter->onData(buffer, false);
  }

  // Bytes the accepted tunnel carries for replay, or empty when none.
  std::string establishedResidual() {
    if (io_handle_->established_connections_.empty()) {
      return "<no tunnel>";
    }
    const auto& residual = io_handle_->established_connections_.front().residual_bytes;
    return residual == nullptr ? "" : residual->toString();
  }

  // Backoff the io handle scheduled for the dialed host after its last failure.
  std::chrono::milliseconds dialedHostBackoff() {
    const auto& info = io_handle_->host_to_conn_info_map_.at("192.168.1.1");
    return std::chrono::duration_cast<std::chrono::milliseconds>(info.backoff_until -
                                                                 info.last_failure_time);
  }

  // The tagged handshake counter for a result and, for failures, a reason.
  uint64_t handshakeCount(absl::string_view result, absl::string_view reason = "") {
    auto& scope = extension_->getStatsScope();
    Stats::SymbolTable& symbols = scope.symbolTable();
    Stats::StatNameManagedStorage base("reverse_connections.handshake", symbols);
    Stats::StatNameManagedStorage worker_key("worker", symbols);
    Stats::StatNameManagedStorage worker_value("worker_0", symbols);
    Stats::StatNameManagedStorage cluster_key("cluster", symbols);
    Stats::StatNameManagedStorage cluster_value("test-cluster", symbols);
    Stats::StatNameManagedStorage result_key("result", symbols);
    Stats::StatNameManagedStorage result_value(result, symbols);
    Stats::StatNameManagedStorage reason_key("failure_reason", symbols);
    Stats::StatNameManagedStorage reason_value(reason, symbols);
    Stats::StatNameTagVector tags{{worker_key.statName(), worker_value.statName()},
                                  {cluster_key.statName(), cluster_value.statName()},
                                  {result_key.statName(), result_value.statName()}};
    if (!reason.empty()) {
      tags.push_back({reason_key.statName(), reason_value.statName()});
    }
    return Stats::Utility::counterFromStatNames(scope, {base.statName()}, tags).value();
  }

  // Test Data Setup Helpers.

  void addHostConnectionInfo(const std::string& host_address, const std::string& cluster_name,
                             uint32_t target_count) {
    io_handle_->host_to_conn_info_map_.emplace(
        host_address, ReverseConnectionIOHandle::HostConnectionInfo(host_address, cluster_name,
                                                                    target_count, dispatcher_));
  }

  // Helper to create a mock host.
  Upstream::HostConstSharedPtr createMockHost(const std::string& address) {
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
    auto mock_address = std::make_shared<Network::Address::Ipv4Instance>(address, 8080);
    EXPECT_CALL(*mock_host, address()).WillRepeatedly(Return(mock_address));
    return mock_host;
  }

  // Helper method to set up mock connection with proper socket expectations.
  std::unique_ptr<NiceMock<Network::MockClientConnection>> setupMockConnection() {
    auto mock_connection = getDeletableConn(dispatcher_);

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

    // Cast the mock to the base ConnectionSocket type and store it in member variable.
    mock_socket_ = std::unique_ptr<Network::ConnectionSocket>(mock_socket_ptr.release());

    // Set up connection expectations for getSocket()
    EXPECT_CALL(*mock_connection, getSocket()).WillRepeatedly(ReturnRef(mock_socket_));

    return mock_connection;
  }

  // Test fixtures.
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};
  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config_;
  std::unique_ptr<ReverseTunnelInitiatorExtension> extension_;
  std::unique_ptr<ReverseConnectionIOHandle> io_handle_;
  std::unique_ptr<ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>> tls_slot_;
  std::shared_ptr<DownstreamSocketThreadLocal> thread_local_registry_;

  // Mock socket for testing.
  std::unique_ptr<Network::ConnectionSocket> mock_socket_;

  // Upstream state backing dialOneTunnel().
  std::shared_ptr<NiceMock<Upstream::MockThreadLocalCluster>> dial_cluster_;
  std::shared_ptr<NiceMock<Upstream::MockPrioritySet>> dial_priority_set_;
  Upstream::HostConstSharedPtr dial_host_;
};

// Test RCConnectionWrapper::connect() method with HTTP/1.1 handshake success
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeSuccess) {
  // Create a mock connection.
  auto mock_connection = getDeletableConn(dispatcher_);

  // Set up connection expectations.
  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  // Set up socket expectations for address info.
  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  // Set up connection info provider expectations directly on the mock connection.
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  // Create a mock host.
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Call connect() method.
  wrapper.connect("test-tenant", "test-cluster", "test-node");
}

// Test RCConnectionWrapper::connect() honors custom request paths.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeWithCustomRequestPath) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  Http1InitiatorFraming framing;
  framing.request_path = "/custom/handshake";
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  EXPECT_THAT(encoded_request, HasSubstr("GET /custom/handshake HTTP/1.1"));
}

// Test RCConnectionWrapper::connect() includes additional headers in the handshake request.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeWithAdditionalHeaders) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
  handshake_headers->push_back(makeHandshakeHeader("x-custom-auth", "token123"));
  handshake_headers->push_back(makeHandshakeHeader("x-request-id", "abc-def"));
  Http1InitiatorFraming framing;
  framing.formatted_headers =
      std::make_shared<Http1HandshakeHeaders>(Http1HandshakeHeaders{handshake_headers});
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  EXPECT_THAT(encoded_request, HasSubstr("x-custom-auth: token123"));
  EXPECT_THAT(encoded_request, HasSubstr("x-request-id: abc-def"));
}

// Test that additional headers with OVERWRITE_IF_EXISTS_OR_ADD replace existing headers.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeAdditionalHeadersOverwrite) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
  handshake_headers->push_back(
      makeHandshakeHeader("host", "custom-host:9090",
                          envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS_OR_ADD));
  Http1InitiatorFraming framing;
  framing.formatted_headers =
      std::make_shared<Http1HandshakeHeaders>(Http1HandshakeHeaders{handshake_headers});
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  // Verify the host was overwritten (not duplicated).
  EXPECT_THAT(encoded_request, HasSubstr("host: custom-host:9090"));
  EXPECT_EQ(encoded_request.find("192.168.1.1:8080"), std::string::npos);
}

// Test ADD_IF_ABSENT: header is added when absent, skipped when present.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeAdditionalHeadersAddIfAbsent) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
  // "host" already exists, so ADD_IF_ABSENT should skip "should-not-appear".
  handshake_headers->push_back(makeHandshakeHeader(
      "host", "should-not-appear", envoy::config::core::v3::HeaderValueOption::ADD_IF_ABSENT));
  // "x-new-header" is absent, so ADD_IF_ABSENT should add it.
  handshake_headers->push_back(makeHandshakeHeader(
      "x-new-header", "new-value", envoy::config::core::v3::HeaderValueOption::ADD_IF_ABSENT));
  Http1InitiatorFraming framing;
  framing.formatted_headers =
      std::make_shared<Http1HandshakeHeaders>(Http1HandshakeHeaders{handshake_headers});
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  // "host" was already set, so ADD_IF_ABSENT should not add "should-not-appear".
  EXPECT_EQ(encoded_request.find("should-not-appear"), std::string::npos);
  // "x-new-header" was absent, so ADD_IF_ABSENT should add it.
  EXPECT_THAT(encoded_request, HasSubstr("x-new-header: new-value"));
}

// Test OVERWRITE_IF_EXISTS: overwrites existing header, does nothing for absent header.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeAdditionalHeadersOverwriteIfExists) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
  // "host" exists, so OVERWRITE_IF_EXISTS should replace it.
  handshake_headers->push_back(makeHandshakeHeader(
      "host", "overwritten-host", envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS));
  // "x-nonexistent" doesn't exist, so OVERWRITE_IF_EXISTS should be a no-op.
  handshake_headers->push_back(
      makeHandshakeHeader("x-nonexistent", "should-not-appear",
                          envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS));
  Http1InitiatorFraming framing;
  framing.formatted_headers =
      std::make_shared<Http1HandshakeHeaders>(Http1HandshakeHeaders{handshake_headers});
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  // "host" existed, so OVERWRITE_IF_EXISTS should replace it.
  EXPECT_THAT(encoded_request, HasSubstr("host: overwritten-host"));
  EXPECT_EQ(encoded_request.find("192.168.1.1:8080"), std::string::npos);
  // "x-nonexistent" didn't exist, so OVERWRITE_IF_EXISTS should not add it.
  EXPECT_EQ(encoded_request.find("should-not-appear"), std::string::npos);
}

// When a value formatter is configured, the additional header value is substituted.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeFormatterHeaders) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  Formatter::CommandParserPtrVector command_parsers;
  command_parsers.push_back(std::make_unique<Formatter::TestCommandParser>());
  auto handshake_headers = std::make_shared<std::vector<HandshakeHeader>>();
  handshake_headers->push_back(
      makeHandshakeHeader("authorization", "Bearer %COMMAND_EXTENSION()%",
                          envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD,
                          std::move(command_parsers)));
  Http1InitiatorFraming framing;
  framing.formatted_headers =
      std::make_shared<Http1HandshakeHeaders>(Http1HandshakeHeaders{handshake_headers});
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  EXPECT_THAT(encoded_request, HasSubstr("authorization: Bearer TestFormatter"));
}

// With formatters unset, additional_headers are applied literally including '%'
// that would otherwise fail format-string parsing.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeLiteralHeaders) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  ReverseConnectionSocketConfig custom_config = createDefaultTestConfig();
  envoy::config::core::v3::HeaderValueOption hdr;
  hdr.mutable_header()->set_key("x-literal");
  hdr.mutable_header()->set_value("100% literal");
  Http1InitiatorFraming framing;
  framing.additional_headers.push_back(hdr);
  // No formatted headers are published -> literal application path.
  auto local_io_handle = createTestIOHandle(custom_config, std::move(framing));

  RCConnectionWrapper wrapper(*local_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");

  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  EXPECT_THAT(encoded_request, HasSubstr("x-literal: 100% literal"));
}

// Exercises the full ReverseTunnelInitiator::socket() -> io_handle -> wrapper path. The socket and
// its handshake factory exist before onServerInitialized() publishes the formatters, so the dial
// must read them live and send the formatted value, not the raw literal.
TEST_F(RCConnectionWrapperTest, HandshakeHeadersResolvedThroughSocketPathAfterInit) {
  Envoy::Formatter::TestCommandFactory factory;
  Registry::InjectFactory<Envoy::Formatter::CommandParserFactory> register_factory(factory);

  // Build a handshake-configured extension, but do NOT initialize it yet: at server startup the
  // ListenerManager can create the reverse-connection listen socket before onServerInitialized()
  // runs, which is precisely what triggers the bug.
  auto handshake_config = config_;
  auto* hdr = handshake_config.mutable_http_handshake()->add_additional_headers();
  hdr->mutable_header()->set_key("authorization");
  hdr->mutable_header()->set_value("Bearer %COMMAND_EXTENSION()%");
  auto* formatter = handshake_config.mutable_http_handshake()->add_formatters();
  formatter->set_name("envoy.formatter.TestFormatter");
  std::ignore = formatter->mutable_typed_config()->PackFrom(Protobuf::StringValue());

  auto live_tls_slot =
      ThreadLocal::TypedSlot<DownstreamSocketThreadLocal>::makeUnique(thread_local_);
  live_tls_slot->set([registry = thread_local_registry_](Event::Dispatcher&) { return registry; });

  // Create the reverse-connection socket through the genuine initiator path while the extension is
  // still uninitialized.
  ReverseTunnelInitiator initiator;
  auto created_extension = initiator.createBootstrapExtension(handshake_config, context_);
  ASSERT_TRUE(created_extension.ok());
  auto* live_extension = initiator.getExtension();
  ASSERT_NE(live_extension, nullptr);
  live_extension->setTestOnlyTLSRegistry(std::move(live_tls_slot));
  ReverseConnectionAddress::ReverseConnectionConfig addr_config;
  addr_config.src_cluster_id = "test-cluster";
  addr_config.src_node_id = "test-node";
  addr_config.src_tenant_id = "test-tenant";
  addr_config.remote_cluster = "remote-cluster";
  addr_config.connection_count = 1;
  auto reverse_address = std::make_shared<ReverseConnectionAddress>(addr_config);
  auto socket = initiator.socket(Network::Socket::Type::Stream, reverse_address,
                                 Network::SocketCreationOptions{});
  auto* io_handle = dynamic_cast<ReverseConnectionIOHandle*>(socket.get());
  ASSERT_NE(io_handle, nullptr);
  // The worker registers and the formatters are built only now, after the socket already exists.
  NiceMock<Server::MockInstance> server;
  live_extension->onServerInitialized(server);

  // Drive a handshake on the real io_handle and confirm the live formatter value is sent.
  auto mock_connection = getDeletableConn(dispatcher_);
  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*io_handle, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");
  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();
  // The live formatter resolves the value; the raw literal must not leak through.
  EXPECT_THAT(encoded_request, HasSubstr("authorization: Bearer TestFormatter"));
  EXPECT_EQ(encoded_request.find("%COMMAND_EXTENSION()%"), std::string::npos);
}

// Test that connect() includes an x-envoy-reverse-tunnel-initiation-time header
// with a valid epoch milliseconds value.
TEST_F(RCConnectionWrapperTest, ConnectIncludesInitiationTimeHeader) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  auto before_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          dispatcher_.timeSource().systemTime().time_since_epoch()) // NO_CHECK_FORMAT(real_time)
          .count();
  (void)wrapper.connect("test-tenant", "test-cluster", "test-node");
  auto after_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          dispatcher_.timeSource().systemTime().time_since_epoch()) // NO_CHECK_FORMAT(real_time)
          .count();

  const std::string encoded_request = captured_buffer.toString();

  // Verify the initiation-time header is present.
  const std::string header_prefix = "x-envoy-reverse-tunnel-initiation-time: ";
  auto pos = encoded_request.find(header_prefix);
  ASSERT_NE(pos, std::string::npos) << "initiation-time header not found in handshake request";

  // Extract and validate the timestamp value.
  auto value_start = pos + header_prefix.size();
  auto value_end = encoded_request.find("\r\n", value_start);
  ASSERT_NE(value_end, std::string::npos);
  std::string timestamp_str = encoded_request.substr(value_start, value_end - value_start);

  int64_t timestamp_ms;
  ASSERT_TRUE(absl::SimpleAtoi(timestamp_str, &timestamp_ms))
      << "initiation-time header value is not a valid integer: " << timestamp_str;
  EXPECT_GE(timestamp_ms, before_ms);
  EXPECT_LE(timestamp_ms, after_ms);
}

// Test that an explicitly supplied initiation time is advertised verbatim rather than the current
// time. This is the mechanism that lets handshake retries during initial establishment carry the
// original episode's intent time.
TEST_F(RCConnectionWrapperTest, ConnectHonorsSuppliedInitiationTime) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // A fixed timestamp well in the past that could never equal "now".
  const int64_t supplied_ms = 1000;
  (void)wrapper.connect("test-tenant", "test-cluster", "test-node", supplied_ms);

  const std::string encoded_request = captured_buffer.toString();
  const std::string header_prefix = "x-envoy-reverse-tunnel-initiation-time: ";
  auto pos = encoded_request.find(header_prefix);
  ASSERT_NE(pos, std::string::npos) << "initiation-time header not found in handshake request";

  auto value_start = pos + header_prefix.size();
  auto value_end = encoded_request.find("\r\n", value_start);
  ASSERT_NE(value_end, std::string::npos);
  std::string timestamp_str = encoded_request.substr(value_start, value_end - value_start);

  int64_t timestamp_ms;
  ASSERT_TRUE(absl::SimpleAtoi(timestamp_str, &timestamp_ms))
      << "initiation-time header value is not a valid integer: " << timestamp_str;
  EXPECT_EQ(timestamp_ms, supplied_ms);
}

// Test that connect() includes the worker-id and connection-id handshake headers, sourced from the
// connection's dispatcher name and connection id respectively.
TEST_F(RCConnectionWrapperTest, ConnectIncludesWorkerAndConnectionIdHeaders) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(98765));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));

  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  Buffer::OwnedImpl captured_buffer;
  EXPECT_CALL(*mock_connection, write(_, _))
      .WillOnce([&captured_buffer](Buffer::Instance& buffer, bool) {
        captured_buffer.add(buffer);
        buffer.drain(buffer.length());
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "550e8400-e29b-41d4-a716-446655440000");
  wrapper.connect("test-tenant", "test-cluster", "test-node");

  const std::string encoded_request = captured_buffer.toString();

  // The worker id is the connection's dispatcher name ("worker_0" in this fixture).
  EXPECT_THAT(encoded_request, HasSubstr("x-envoy-reverse-tunnel-worker-id: worker_0"))
      << "worker-id header not found in handshake request: " << encoded_request;
  // The connection id header must carry the reverse connection UUID, not the numeric connection id.
  EXPECT_THAT(encoded_request, HasSubstr("x-envoy-reverse-tunnel-connection-id: "
                                         "550e8400-e29b-41d4-a716-446655440000"))
      << "connection-id header not found in handshake request: " << encoded_request;
}

// Test RCConnectionWrapper::connect() method with connection write failure.
TEST_F(RCConnectionWrapperTest, ConnectHttpHandshakeWriteFailure) {
  // Create a mock connection that fails to write.
  auto mock_connection = getDeletableConn(dispatcher_);

  // Set up connection expectations.
  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, write(_, _)).WillOnce([](Buffer::Instance&, bool) -> void {
    throw EnvoyException("Write failed");
  });

  // Set up socket expectations.
  auto mock_address = std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1", 8080);
  auto mock_local_address = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 12345);

  // Set up connection info provider expectations directly on the mock connection.
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_address,
                       mock_local_address]() -> const Network::ConnectionInfoProvider& {
        static auto mock_provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local_address, mock_address);
        return *mock_provider;
      });

  // Create a mock host.
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // The write throws and connect() does not catch it.
  try {
    wrapper.connect("test-tenant", "test-cluster", "test-node");
  } catch (const EnvoyException& e) {
    // The connect() method doesn't handle exceptions, so we expect it to throw.
    EXPECT_STREQ(e.what(), "Write failed");
    return; // Exit test early since exception was thrown.
  }
}

// Test RCConnectionWrapper::onHandshakeSuccess method.
TEST_F(RCConnectionWrapperTest, OnHandshakeSuccess) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  // Capture the read filter the handshake installs so responses can be fed through it.
  Network::ReadFilterSharedPtr read_filter;
  ON_CALL(*mock_connection, addReadFilter(_))
      .WillByDefault([&](Network::ReadFilterSharedPtr filter) { read_filter = filter; });
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Get initial stats before onHandshakeSuccess.
  auto initial_stats = extension_->getCrossWorkerStatMap();
  std::string host_stat_name = "test_scope.reverse_connections.host.192.168.1.1.connected";
  std::string cluster_stat_name = "test_scope.reverse_connections.cluster.test-cluster.connected";

  // Handshake stats use labels (tags) for worker, cluster, result, and reason.
  // Base stat name: reverse_connections.handshake (scope will add test_scope. prefix)
  // Tags: worker=worker_0, cluster=test-cluster, result=success
  auto& stats_scope = extension_->getStatsScope();
  std::string base_stat_name = "reverse_connections.handshake";
  Stats::StatNameManagedStorage stat_storage(base_stat_name, stats_scope.symbolTable());

  // Create tags matching the success case.
  Stats::StatNameTagVector tags;
  Stats::StatNameManagedStorage worker_key_storage("worker", stats_scope.symbolTable());
  Stats::StatNameManagedStorage worker_value_storage("worker_0", stats_scope.symbolTable());
  tags.push_back({worker_key_storage.statName(), worker_value_storage.statName()});

  Stats::StatNameManagedStorage cluster_key_storage("cluster", stats_scope.symbolTable());
  Stats::StatNameManagedStorage cluster_value_storage("test-cluster", stats_scope.symbolTable());
  tags.push_back({cluster_key_storage.statName(), cluster_value_storage.statName()});

  Stats::StatNameManagedStorage result_key_storage("result", stats_scope.symbolTable());
  Stats::StatNameManagedStorage result_value_storage("success", stats_scope.symbolTable());
  tags.push_back({result_key_storage.statName(), result_value_storage.statName()});

  auto& handshake_success_counter =
      Stats::Utility::counterFromStatNames(stats_scope, {stat_storage.statName()}, tags);
  uint64_t initial_handshake_success_count = handshake_success_counter.value();

  // Drive a 200 handshake response through the read filter installed by the handshake. Success is
  // deferred to the handoff that runs once dispatch returns, which updates the connected stats.
  ASSERT_NE(read_filter, nullptr);
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  read_filter->onData(response, false);

  // Get stats after the handshake completed.
  auto final_stats = extension_->getCrossWorkerStatMap();

  // Verify that connected stats were incremented.
  EXPECT_EQ(final_stats[host_stat_name], initial_stats[host_stat_name] + 1);
  EXPECT_EQ(final_stats[cluster_stat_name], initial_stats[cluster_stat_name] + 1);

  // Verify that handshake success stat was incremented.
  EXPECT_EQ(handshake_success_counter.value(), initial_handshake_success_count + 1);
}

// Test RCConnectionWrapper::onHandshakeFailure method.
TEST_F(RCConnectionWrapperTest, OnHandshakeFailure) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Get initial stats before onHandshakeFailure.
  auto initial_stats = extension_->getCrossWorkerStatMap();
  std::string host_failed_stat_name = "test_scope.reverse_connections.host.192.168.1.1.failed";
  std::string cluster_failed_stat_name =
      "test_scope.reverse_connections.cluster.test-cluster.failed";

  // Handshake stats use labels (tags) for worker, cluster, result, and failure_reason.
  // Base stat name: reverse_connections.handshake (scope will add test_scope. prefix)
  // Tags: worker=worker_0, cluster=test-cluster, result=failed, failure_reason=http.401
  auto& stats_scope = extension_->getStatsScope();
  std::string base_stat_name = "reverse_connections.handshake";
  Stats::StatNameManagedStorage stat_storage(base_stat_name, stats_scope.symbolTable());

  // Create tags matching the failure case with HTTP 401.
  Stats::StatNameTagVector tags;
  Stats::StatNameManagedStorage worker_key_storage("worker", stats_scope.symbolTable());
  Stats::StatNameManagedStorage worker_value_storage("worker_0", stats_scope.symbolTable());
  tags.push_back({worker_key_storage.statName(), worker_value_storage.statName()});

  Stats::StatNameManagedStorage cluster_key_storage("cluster", stats_scope.symbolTable());
  Stats::StatNameManagedStorage cluster_value_storage("test-cluster", stats_scope.symbolTable());
  tags.push_back({cluster_key_storage.statName(), cluster_value_storage.statName()});

  Stats::StatNameManagedStorage result_key_storage("result", stats_scope.symbolTable());
  Stats::StatNameManagedStorage result_value_storage("failed", stats_scope.symbolTable());
  tags.push_back({result_key_storage.statName(), result_value_storage.statName()});

  Stats::StatNameManagedStorage failure_reason_key_storage("failure_reason",
                                                           stats_scope.symbolTable());
  Stats::StatNameManagedStorage failure_reason_value_storage("http.401", stats_scope.symbolTable());
  tags.push_back({failure_reason_key_storage.statName(), failure_reason_value_storage.statName()});

  auto& handshake_failed_counter =
      Stats::Utility::counterFromStatNames(stats_scope, {stat_storage.statName()}, tags);
  uint64_t initial_handshake_failed_count = handshake_failed_counter.value();

  // Report the handshake failure with an HTTP status error.
  wrapper_ptr->onHandshakeDone(
      HandshakeOutcome::failure(HandshakeFailureReason::httpStatusError("401")), std::nullopt);

  // Get stats after onHandshakeDone.
  auto final_stats = extension_->getCrossWorkerStatMap();

  // Verify that failed stats were incremented.
  EXPECT_EQ(final_stats[host_failed_stat_name], initial_stats[host_failed_stat_name] + 1);
  EXPECT_EQ(final_stats[cluster_failed_stat_name], initial_stats[cluster_failed_stat_name] + 1);

  // Verify that handshake failure stat was incremented.
  EXPECT_EQ(handshake_failed_counter.value(), initial_handshake_failed_count + 1);
}

// Test RCConnectionWrapper::onHandshakeFailure method with EncodeError.
TEST_F(RCConnectionWrapperTest, OnHandshakeFailureEncodeError) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Handshake stats use labels (tags) for worker, cluster, result, and failure_reason.
  // Base stat name: reverse_connections.handshake (scope will add test_scope. prefix)
  // Tags: worker=worker_0, cluster=test-cluster, result=failed, failure_reason=encode_error
  auto& stats_scope = extension_->getStatsScope();
  std::string base_stat_name = "reverse_connections.handshake";
  Stats::StatNameManagedStorage stat_storage(base_stat_name, stats_scope.symbolTable());

  // Create tags matching the encode error failure case.
  Stats::StatNameTagVector tags;
  Stats::StatNameManagedStorage worker_key_storage("worker", stats_scope.symbolTable());
  Stats::StatNameManagedStorage worker_value_storage("worker_0", stats_scope.symbolTable());
  tags.push_back({worker_key_storage.statName(), worker_value_storage.statName()});

  Stats::StatNameManagedStorage cluster_key_storage("cluster", stats_scope.symbolTable());
  Stats::StatNameManagedStorage cluster_value_storage("test-cluster", stats_scope.symbolTable());
  tags.push_back({cluster_key_storage.statName(), cluster_value_storage.statName()});

  Stats::StatNameManagedStorage result_key_storage("result", stats_scope.symbolTable());
  Stats::StatNameManagedStorage result_value_storage("failed", stats_scope.symbolTable());
  tags.push_back({result_key_storage.statName(), result_value_storage.statName()});

  Stats::StatNameManagedStorage failure_reason_key_storage("failure_reason",
                                                           stats_scope.symbolTable());
  Stats::StatNameManagedStorage failure_reason_value_storage("encode_error",
                                                             stats_scope.symbolTable());
  tags.push_back({failure_reason_key_storage.statName(), failure_reason_value_storage.statName()});

  auto& handshake_failed_counter =
      Stats::Utility::counterFromStatNames(stats_scope, {stat_storage.statName()}, tags);
  uint64_t initial_handshake_failed_count = handshake_failed_counter.value();

  // Report the handshake failure with an encode error.
  wrapper_ptr->onHandshakeDone(HandshakeOutcome::failure(HandshakeFailureReason::encodeError()),
                               std::nullopt);

  // Verify that handshake failure stat was incremented.
  EXPECT_EQ(handshake_failed_counter.value(), initial_handshake_failed_count + 1);
}

// Test RCConnectionWrapper::onEvent method with RemoteClose event.
TEST_F(RCConnectionWrapperTest, OnEventRemoteClose) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Get initial stats before onEvent.
  auto& stats_scope = extension_->getStatsScope();
  Stats::StatNameManagedStorage stat_storage("reverse_connections.handshake",
                                             stats_scope.symbolTable());
  Stats::StatNameTagVector tags;
  Stats::StatNameManagedStorage worker_key("worker", stats_scope.symbolTable());
  Stats::StatNameManagedStorage worker_val("worker_0", stats_scope.symbolTable());
  tags.push_back({worker_key.statName(), worker_val.statName()});
  Stats::StatNameManagedStorage cluster_key("cluster", stats_scope.symbolTable());
  Stats::StatNameManagedStorage cluster_val("test-cluster", stats_scope.symbolTable());
  tags.push_back({cluster_key.statName(), cluster_val.statName()});
  Stats::StatNameManagedStorage result_key("result", stats_scope.symbolTable());
  Stats::StatNameManagedStorage result_val("failed", stats_scope.symbolTable());
  tags.push_back({result_key.statName(), result_val.statName()});
  Stats::StatNameManagedStorage reason_key("failure_reason", stats_scope.symbolTable());
  Stats::StatNameManagedStorage reason_val("connection_close", stats_scope.symbolTable());
  tags.push_back({reason_key.statName(), reason_val.statName()});
  auto& close_counter =
      Stats::Utility::counterFromStatNames(stats_scope, {stat_storage.statName()}, tags);
  const uint64_t initial_close_count = close_counter.value();

  // Call onEvent with RemoteClose event.
  wrapper_ptr->onEvent(Network::ConnectionEvent::RemoteClose);

  // Premature closes before handshake completion increment the connection_close failure stat.
  EXPECT_EQ(close_counter.value(), initial_close_count + 1);
}

// Test RCConnectionWrapper::onEvent method with Connected event (should be ignored)
TEST_F(RCConnectionWrapperTest, OnEventConnected) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Get initial stats before onEvent.
  auto initial_stats = extension_->getCrossWorkerStatMap();

  // Call onEvent with Connected event (should be ignored)
  wrapper_ptr->onEvent(Network::ConnectionEvent::Connected);

  // Get stats after onEvent.
  auto final_stats = extension_->getCrossWorkerStatMap();

  // Verify that Connected event doesn't change stats (it should be ignored)
  // The stats should remain the same.
  EXPECT_EQ(final_stats, initial_stats);
}

// Test RCConnectionWrapper::onEvent method with null connection.
TEST_F(RCConnectionWrapperTest, OnEventWithNullConnection) {
  // Set up thread local slot first so stats can be properly tracked.
  setupThreadLocalSlot();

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

  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  Upstream::MockHost::MockCreateConnectionData success_conn_data;
  success_conn_data.connection_ = mock_connection.get();
  success_conn_data.host_description_ = mock_host;

  EXPECT_CALL(*mock_thread_local_cluster, tcpConn_(_)).WillOnce(Return(success_conn_data));

  mock_connection.release();

  // Call initiateOneReverseConnection to create the wrapper and add it to the map.
  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);

  // Verify wrapper was created and mapped.
  const auto& connection_wrappers = getConnectionWrappers();
  EXPECT_EQ(connection_wrappers.size(), 1);

  const auto& wrapper_to_host_map = getConnWrapperToHostMap();
  EXPECT_EQ(wrapper_to_host_map.size(), 1);

  RCConnectionWrapper* wrapper_ptr = connection_wrappers[0].get();
  EXPECT_EQ(wrapper_to_host_map.at(wrapper_ptr), "192.168.1.1");

  // Get initial stats before onEvent.
  auto initial_stats = extension_->getCrossWorkerStatMap();

  // Call onEvent with RemoteClose event.
  wrapper_ptr->onEvent(Network::ConnectionEvent::RemoteClose);

  // Get stats after onEvent.
  auto final_stats = extension_->getCrossWorkerStatMap();

  // Verify that the event was handled gracefully even with connection closure.
  // The exact behavior depends on the implementation, but it should not crash.
}

// In upgrade mode, connect() emits `Connection: Upgrade` + `Upgrade: reverse-tunnel`
// in the handshake request. Verifies by capturing the bytes written by the encoder.
TEST_F(RCConnectionWrapperTest, ConnectEmitsUpgradeHeaders) {
  ReverseConnectionSocketConfig upgrade_config = createDefaultTestConfig();
  Http1InitiatorFraming upgrade_framing;
  upgrade_framing.use_http_upgrade = true;
  auto upgrade_io_handle = createTestIOHandle(upgrade_config, std::move(upgrade_framing));

  auto mock_connection = getDeletableConn(dispatcher_);
  std::string written;
  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(43));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([&](Buffer::Instance& buffer, bool) {
    written.append(buffer.toString());
    buffer.drain(buffer.length());
  });

  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*upgrade_io_handle, std::move(mock_connection), mock_host,
                              "test-cluster", "test-conn-id");
  (void)wrapper.connect("tenant", "cluster", "node");

  EXPECT_THAT(written, testing::HasSubstr("upgrade: reverse-tunnel"));
  EXPECT_THAT(written, testing::HasSubstr("connection: upgrade"));
}

// Feed invalid bytes through the handshake's read filter after connect() to exercise the
// codec dispatch error path.
TEST_F(RCConnectionWrapperTest, DispatchHttp1ErrorPath) {
  auto mock_connection = getDeletableConn(dispatcher_);

  // Capture the read filter the handshake installs.
  Network::ReadFilterSharedPtr read_filter;
  ON_CALL(*mock_connection, addReadFilter(_))
      .WillByDefault([&](Network::ReadFilterSharedPtr filter) { read_filter = filter; });

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(42));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  // Allow writes made by the HTTP/1 encoder and drain them to simulate kernel behavior.
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
    buffer.drain(buffer.length());
  });

  // Provide connection info provider.
  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");
  // Initialize the handshake inside the wrapper.
  (void)wrapper.connect("tenant", "cluster", "node");

  // Feed clearly invalid/non-HTTP bytes through the filter to exercise the error log path.
  ASSERT_NE(read_filter, nullptr);
  Buffer::OwnedImpl invalid_bytes("\x00\x01garbage");
  read_filter->onData(invalid_bytes, false);
}

// 403 responses have a body, so decodeHeaders() runs inside Http1::dispatch().
// close() must happen after dispatch returns (wrapper shutdown), not on that stack.
TEST_F(RCConnectionWrapperTest, DispatchForbiddenWithBodyDoesNotCloseDuringDispatch) {
  auto mock_connection = getDeletableConn(dispatcher_);

  // Capture the read filter the handshake installs.
  Network::ReadFilterSharedPtr read_filter;
  ON_CALL(*mock_connection, addReadFilter(_))
      .WillByDefault([&](Network::ReadFilterSharedPtr filter) { read_filter = filter; });

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, removeReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(42));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
    buffer.drain(buffer.length());
  });
  EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));

  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  addHostConnectionInfo("10.0.0.1:80", "test-cluster", 1);

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");
  wrapper->connect("tenant", "cluster", "node");

  RCConnectionWrapper* wrapper_ptr = wrapper.get();
  pushConnectionWrapper(std::move(wrapper));
  addWrapperToHostMap(wrapper_ptr, "10.0.0.1:80");

  ASSERT_NE(read_filter, nullptr);
  Buffer::OwnedImpl response("HTTP/1.1 403 Forbidden\r\n"
                             "Content-Type: text/plain\r\n"
                             "Content-Length: 18\r\n"
                             "\r\n"
                             "validation_failed");
  read_filter->onData(response, false);

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());

  // onConnectionDone deferred-deletes the wrapper, and shutdown() closes after dispatch.
  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

// A silent peer that completes TCP but never answers must release the slot once the handshake
// deadline fires.
TEST_F(RCConnectionWrapperTest, HandshakeTimeoutReleasesSlot) {
  setupThreadLocalSlot();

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

  // Capture the handshake deadline timer so it can be fired directly, and verify the configured 15s
  // default is applied.
  auto* handshake_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*handshake_timer, enableTimer(std::chrono::milliseconds(15000), _));

  initiateOneReverseConnection("test-cluster", "192.168.1.1", mock_host);
  ASSERT_EQ(getConnectionWrappers().size(), 1);

  // Fire the deadline. The attempt fails and the wrapper is torn down.
  handshake_timer->invokeCallback();

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());
  auto stat_map = extension_->getCrossWorkerStatMap();
  EXPECT_EQ(stat_map["test_scope.reverse_connections.host.192.168.1.1.failed"], 1);
  EXPECT_EQ(handshakeCount("failed", "timeout"), 1);
  EXPECT_EQ(handshakeCount("failed", "connection_close"), 0);

  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

// A local close before the handshake completes is terminal and releases the slot, the same as a
// remote close.
TEST_F(RCConnectionWrapperTest, LocalCloseFailsHandshake) {
  auto mock_connection = getDeletableConn(dispatcher_);
  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(7));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
    buffer.drain(buffer.length());
  });

  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  addHostConnectionInfo("10.0.0.1:80", "test-cluster", 1);
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");
  wrapper->connect("tenant", "cluster", "node");
  RCConnectionWrapper* wrapper_ptr = wrapper.get();
  pushConnectionWrapper(std::move(wrapper));
  addWrapperToHostMap(wrapper_ptr, "10.0.0.1:80");

  wrapper_ptr->onEvent(Network::ConnectionEvent::LocalClose);

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_TRUE(getConnWrapperToHostMap().empty());

  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

// A close disarms the handshake deadline, and a close after a terminal outcome does not notify
// the parent again.
TEST_F(RCConnectionWrapperTest, CloseDisarmsDeadlineAndIsIgnoredAfterOutcome) {
  const auto make_connection = [this]() {
    auto mock_connection = getDeletableConn(dispatcher_);
    EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
    EXPECT_CALL(*mock_connection, addReadFilter(_));
    EXPECT_CALL(*mock_connection, connect());
    EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(7));
    EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
    EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
      buffer.drain(buffer.length());
    });
    auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
    auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
    EXPECT_CALL(*mock_connection, connectionInfoProvider())
        .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
          static auto provider =
              std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
          return *provider;
        });
    return mock_connection;
  };
  const auto add_wrapper = [this](Network::ClientConnectionPtr connection) {
    addHostConnectionInfo("10.0.0.1:80", "test-cluster", 1);
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(connection),
                                                         mock_host, "test-cluster", "test-conn-id");
    wrapper->connect("tenant", "cluster", "node");
    RCConnectionWrapper* wrapper_ptr = wrapper.get();
    pushConnectionWrapper(std::move(wrapper));
    addWrapperToHostMap(wrapper_ptr, "10.0.0.1:80");
    return wrapper_ptr;
  };

  // A close before any outcome disarms the deadline before notifying the parent.
  {
    auto* handshake_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
    RCConnectionWrapper* wrapper_ptr = add_wrapper(make_connection());
    EXPECT_CALL(*handshake_timer, disableTimer());
    wrapper_ptr->onEvent(Network::ConnectionEvent::RemoteClose);
    EXPECT_TRUE(getConnectionWrappers().empty());
  }

  // A close after a failure outcome is dropped: the parent already removed the wrapper.
  {
    new NiceMock<Event::MockTimer>(&dispatcher_);
    RCConnectionWrapper* wrapper_ptr = add_wrapper(make_connection());
    wrapper_ptr->onHandshakeDone(HandshakeOutcome::failure(HandshakeFailureReason::timeout()),
                                 std::nullopt);
    EXPECT_TRUE(getConnectionWrappers().empty());
    EXPECT_LOG_NOT_CONTAINS("error", "Wrapper not found",
                            wrapper_ptr->onEvent(Network::ConnectionEvent::RemoteClose));
  }

  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

// Test that destructor invokes shutdown when not already called.
TEST_F(RCConnectionWrapperTest, DestructorInvokesShutdown) {
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(777));

  {
    RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                                "test-conn-id");
    // No explicit shutdown; leaving scope should run destructor which calls shutdown.
  }
}

// Test RCConnectionWrapper::releaseConnection method.
TEST_F(RCConnectionWrapperTest, ReleaseConnection) {
  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Verify connection exists before release.
  EXPECT_NE(wrapper.getConnection(), nullptr);

  // Release the connection.
  auto released_connection = wrapper.releaseConnection();

  // Verify connection was released.
  EXPECT_NE(released_connection, nullptr);
  EXPECT_EQ(wrapper.getConnection(), nullptr);
}

// releaseConnection() must detach the wrapper's connection callbacks and the handshake's read
// filter before transferring ownership, so the handed-off connection no longer references the
// soon-to-be-deleted wrapper. A second call must be a safe no-op (no double detach).
TEST_F(RCConnectionWrapperTest, ReleaseConnectionDetachesCallbacksAndReadFilter) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, removeReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(43));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
    buffer.drain(buffer.length());
  });
  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");
  (void)wrapper.connect("tenant", "cluster", "node");

  auto released_connection = wrapper.releaseConnection();
  EXPECT_NE(released_connection, nullptr);
  EXPECT_EQ(wrapper.getConnection(), nullptr);

  // Releasing again returns null and does not re-detach (the EXPECT_CALLs above are Times(1)).
  EXPECT_EQ(wrapper.releaseConnection(), nullptr);
}

// shutdown() must detach callbacks/filters, close an open connection, then hand it to the
// dispatcher's deferred-delete queue so ConnectionImpl is not destroyed with an open socket.
TEST_F(RCConnectionWrapperTest, ShutdownDetachesAndDefersConnectionDeletion) {
  auto mock_connection = getDeletableConn(dispatcher_);

  EXPECT_CALL(*mock_connection, addConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, addReadFilter(_));
  EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
  EXPECT_CALL(*mock_connection, removeReadFilter(_));
  EXPECT_CALL(*mock_connection, connect());
  EXPECT_CALL(*mock_connection, close(Network::ConnectionCloseType::NoFlush));
  EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(4242));
  EXPECT_CALL(*mock_connection, write(_, _)).WillRepeatedly([](Buffer::Instance& buffer, bool) {
    buffer.drain(buffer.length());
  });
  auto mock_remote = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80);
  auto mock_local = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 10001);
  EXPECT_CALL(*mock_connection, connectionInfoProvider())
      .WillRepeatedly([mock_remote, mock_local]() -> const Network::ConnectionInfoProvider& {
        static auto provider =
            std::make_unique<Network::ConnectionInfoSetterImpl>(mock_local, mock_remote);
        return *provider;
      });

  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");
  (void)wrapper.connect("tenant", "cluster", "node");

  const size_t deferred_before = dispatcher_.to_delete_.size();
  wrapper.shutdown();

  // Connection ownership transferred to the deferred-delete queue, not destroyed inline.
  EXPECT_EQ(wrapper.getConnection(), nullptr);
  EXPECT_EQ(dispatcher_.to_delete_.size(), deferred_before + 1);
}

// Test RCConnectionWrapper::getConnection method.
TEST_F(RCConnectionWrapperTest, GetConnection) {
  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Get the connection.
  auto* connection = wrapper.getConnection();

  // Verify connection is returned.
  EXPECT_NE(connection, nullptr);

  // Test after release.
  wrapper.releaseConnection();
  EXPECT_EQ(wrapper.getConnection(), nullptr);
}

// Test RCConnectionWrapper::getHost method.
TEST_F(RCConnectionWrapperTest, GetHost) {
  // Create a mock connection and host with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Get the host.
  auto host = wrapper.getHost();

  // Verify host is returned.
  EXPECT_EQ(host, mock_host);
}

// Test RCConnectionWrapper::onAboveWriteBufferHighWatermark method (no-op)
TEST_F(RCConnectionWrapperTest, OnAboveWriteBufferHighWatermark) {
  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Call onAboveWriteBufferHighWatermark - should be a no-op.
  wrapper.onAboveWriteBufferHighWatermark();
}

// Test RCConnectionWrapper::onBelowWriteBufferLowWatermark method (no-op)
TEST_F(RCConnectionWrapperTest, OnBelowWriteBufferLowWatermark) {
  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Call onBelowWriteBufferLowWatermark - should be a no-op.
  wrapper.onBelowWriteBufferLowWatermark();
}

// Test RCConnectionWrapper::shutdown method.
TEST_F(RCConnectionWrapperTest, Shutdown) {
  // Test 1: Shutdown with open connection.
  {
    auto mock_connection = setupMockConnection();
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

    // Set up connection expectations for open connection.
    EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
    EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
    EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12345));

    RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                                "test-conn-id");

    EXPECT_NE(wrapper.getConnection(), nullptr);
    wrapper.shutdown();
    EXPECT_EQ(wrapper.getConnection(), nullptr);
  }
  // Test 2: Shutdown with already closed connection.
  {
    auto mock_connection = setupMockConnection();
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

    // Set up connection expectations for closed connection.
    EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
    EXPECT_CALL(*mock_connection, state())
        .WillRepeatedly(Return(Network::Connection::State::Closed));
    // shutdown() defers destruction of the connection via the dispatcher rather than
    // closing it explicitly, so close() is never invoked here.
    EXPECT_CALL(*mock_connection, close(_)).Times(0);
    EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12346));

    RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                                "test-conn-id");

    EXPECT_NE(wrapper.getConnection(), nullptr);
    wrapper.shutdown();
    EXPECT_EQ(wrapper.getConnection(), nullptr);
  }

  // Test 3: Shutdown with closing connection.
  {
    auto mock_connection = setupMockConnection();
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

    // Set up connection expectations for closing connection.
    EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
    EXPECT_CALL(*mock_connection, state())
        .WillRepeatedly(Return(Network::Connection::State::Closing));
    // shutdown() defers destruction of the connection via the dispatcher rather than
    // closing it explicitly, so close() is never invoked here.
    EXPECT_CALL(*mock_connection, close(_)).Times(0);
    EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12347));

    RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                                "test-conn-id");

    EXPECT_NE(wrapper.getConnection(), nullptr);
    wrapper.shutdown();
    EXPECT_EQ(wrapper.getConnection(), nullptr);
  }
  // Test 4: Shutdown with null connection (should be safe)
  {
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

    // Create wrapper with null connection.
    RCConnectionWrapper wrapper(*io_handle_, nullptr, mock_host, "test-cluster", "test-conn-id");

    EXPECT_EQ(wrapper.getConnection(), nullptr);
    wrapper.shutdown(); // Should not crash
    EXPECT_EQ(wrapper.getConnection(), nullptr);
  }
  // Test 5: Multiple shutdown calls (should be safe)
  {
    auto mock_connection = getDeletableConn(dispatcher_);
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

    // Set up connection expectations.
    EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
    EXPECT_CALL(*mock_connection, state()).WillRepeatedly(Return(Network::Connection::State::Open));
    EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(12348));

    RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                                "test-conn-id");

    EXPECT_NE(wrapper.getConnection(), nullptr);

    // First shutdown.
    wrapper.shutdown();
    EXPECT_EQ(wrapper.getConnection(), nullptr);

    // Second shutdown (should be safe)
    wrapper.shutdown();
    EXPECT_EQ(wrapper.getConnection(), nullptr);
  }
}

// Test all no-op methods in RCConnectionWrapper.
TEST_F(RCConnectionWrapperTest, NoOpMethods) {
  // Create a mock connection with proper socket setup.
  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();

  // Create RCConnectionWrapper with the mock connection.
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  // Test Network::ConnectionCallbacks no-op methods
  wrapper.onAboveWriteBufferHighWatermark();
  wrapper.onBelowWriteBufferLowWatermark();
}

// Verify shutdown with already-null connection doesn't crash.
TEST_F(RCConnectionWrapperTest, ShutdownIsIdempotent) {
  auto mock_connection = getDeletableConn(dispatcher_);
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  EXPECT_CALL(*mock_connection, id()).WillRepeatedly(Return(999));
  EXPECT_CALL(*mock_connection, removeConnectionCallbacks(_));
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");

  wrapper->shutdown();
  ASSERT_EQ(wrapper->getConnection(), nullptr);

  wrapper->shutdown();
  ASSERT_EQ(wrapper->getConnection(), nullptr);

  wrapper.reset();
}

// A read filter cleared on teardown swallows data without reaching the wrapper.
TEST_F(RCConnectionWrapperTest, ClearedReadFilterSwallowsData) {
  auto mock_connection = getDeletableConn(dispatcher_);
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*io_handle_, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");
  SimpleConnReadFilter filter(wrapper);
  filter.clearParent();

  const std::string response = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";
  Buffer::OwnedImpl buffer(response);
  EXPECT_EQ(filter.onData(buffer, false), Network::FilterStatus::StopIteration);
  EXPECT_EQ(buffer.toString(), response);
}

// Bytes the responder coalesced with a 200 reach the accepted tunnel for replay.
TEST_F(RCConnectionWrapperTest, ResidualCoalescedWith200ReachesTunnel) {
  auto read_filter = dialOneTunnel();
  feed(read_filter, "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\nresidual-bytes");

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_EQ(establishedResidual(), "residual-bytes");
}

// Post-101 bytes in upgrade mode reach the accepted tunnel for replay.
TEST_F(RCConnectionWrapperTest, ResidualAfter101ReachesTunnel) {
  ReverseConnectionSocketConfig upgrade_config = createDefaultTestConfig();
  Http1InitiatorFraming upgrade_framing;
  upgrade_framing.use_http_upgrade = true;
  io_handle_ = createTestIOHandle(upgrade_config, std::move(upgrade_framing));

  auto read_filter = dialOneTunnel();
  feed(read_filter, "HTTP/1.1 101 Switching Protocols\r\nconnection: upgrade\r\n"
                    "upgrade: reverse-tunnel\r\n\r\npost-upgrade");

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_EQ(establishedResidual(), "post-upgrade");
}

// A response split across reads completes on the second read only.
TEST_F(RCConnectionWrapperTest, ResponseSplitAcrossReads) {
  auto read_filter = dialOneTunnel();
  const uint64_t successes = handshakeCount("success");

  feed(read_filter, "HTTP/1.1 200 OK\r\ncont");
  EXPECT_EQ(getConnectionWrappers().size(), 1);
  EXPECT_EQ(handshakeCount("success"), successes);
  EXPECT_EQ(establishedResidual(), "<no tunnel>");

  feed(read_filter, "ent-length: 0\r\n\r\n");
  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_EQ(handshakeCount("success"), successes + 1);
  EXPECT_EQ(establishedResidual(), "");
}

// A 429 Retry-After hint becomes the host's backoff instead of the computed one.
TEST_F(RCConnectionWrapperTest, RetryAfterSetsHostBackoff) {
  auto read_filter = dialOneTunnel();
  feed(read_filter, "HTTP/1.1 429 Too Many Requests\r\ncontent-length: 0\r\n"
                    "retry-after: 7\r\n\r\n");

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_EQ(handshakeCount("failed", "http.429"), 1);
  EXPECT_GE(dialedHostBackoff(), std::chrono::milliseconds(7000));
}

// A socket config without a handshake factory fails the dial loudly instead of dereferencing it.
TEST_F(RCConnectionWrapperTest, ConnectWithoutConfiguratorFails) {
  ReverseConnectionSocketConfig bare_config = createDefaultTestConfig();
  auto bare_handle = std::make_unique<ReverseConnectionIOHandle>(-1, bare_config, cluster_manager_,
                                                                 *extension_, *stats_scope_);
  auto mock_connection = getDeletableConn(dispatcher_);
  EXPECT_CALL(*mock_connection, addReadFilter(_)).Times(0);
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*bare_handle, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  EXPECT_ENVOY_BUG(wrapper.connect("test-tenant", "test-cluster", "test-node"),
                   "socket config carries no handshake configurator");
}

namespace {

// Counts the calls a scripted handshake receives after start().
struct HandshakeCallCounts {
  int cancels{0};
  int reads{0};
};

class ScriptedStartHandshake : public InitiatorHandshake {
public:
  ScriptedStartHandshake(InitiatorHandshakeCallbacks& callbacks, HandshakeOutcome outcome,
                         HandshakeCallCounts& counts)
      : callbacks_(callbacks), outcome_(std::move(outcome)), counts_(counts) {}
  void start(std::optional<int64_t>) override {
    callbacks_.onHandshakeDone(outcome_, std::nullopt);
  }
  void onData(Buffer::Instance&) override { ++counts_.reads; }
  void cancel() override { ++counts_.cancels; }
  Buffer::InstancePtr takeResidual() override { return nullptr; }

private:
  InitiatorHandshakeCallbacks& callbacks_;
  HandshakeOutcome outcome_;
  HandshakeCallCounts& counts_;
};

class ScriptedStartConfigurator : public InitiatorHandshakeConfigurator {
public:
  ScriptedStartConfigurator(HandshakeOutcome outcome, HandshakeCallCounts& counts)
      : outcome_(std::move(outcome)), counts_(counts) {}
  std::unique_ptr<InitiatorHandshake>
  createHandshake(InitiatorHandshakeCallbacks& callbacks) const override {
    return std::make_unique<ScriptedStartHandshake>(callbacks, outcome_, counts_);
  }

private:
  HandshakeOutcome outcome_;
  HandshakeCallCounts& counts_;
};

} // namespace

// A synchronous failure reported from start() disarms the handshake deadline, stops later reads
// from reaching the handshake, and cancels the handshake on teardown.
TEST_F(RCConnectionWrapperTest, FailureInsideStartCancelsAndStopsReads) {
  HandshakeCallCounts counts;
  ReverseConnectionSocketConfig config = createDefaultTestConfig();
  config.handshake_configurator = std::make_shared<ScriptedStartConfigurator>(
      HandshakeOutcome::failure("start failed"), counts);
  auto handle = std::make_unique<ReverseConnectionIOHandle>(-1, config, cluster_manager_,
                                                            *extension_, *stats_scope_);
  auto mock_connection = getDeletableConn(dispatcher_);
  auto* handshake_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*handshake_timer, disableTimer());
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  RCConnectionWrapper wrapper(*handle, std::move(mock_connection), mock_host, "test-cluster",
                              "test-conn-id");

  wrapper.connect("test-tenant", "test-cluster", "test-node");

  Buffer::OwnedImpl late("late bytes");
  wrapper.onHandshakeData(late);
  EXPECT_EQ(counts.reads, 0);

  wrapper.shutdown();
  EXPECT_EQ(counts.cancels, 1);
}

// A custom handshake reporting synchronous success inside start() releases the connection before
// start() returns; connect() must not touch connection_ afterwards.
TEST_F(RCConnectionWrapperTest, SuccessInsideStartReleasesConnectionWithoutCrash) {
  setupThreadLocalSlot();
  HandshakeCallCounts counts;
  ReverseConnectionSocketConfig config = createDefaultTestConfig();
  config.handshake_configurator =
      std::make_shared<ScriptedStartConfigurator>(HandshakeOutcome::success(), counts);
  io_handle_ = std::make_unique<ReverseConnectionIOHandle>(-1, config, cluster_manager_,
                                                           *extension_, *stats_scope_);
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  auto* handshake_timer = new NiceMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*handshake_timer, disableTimer()).Times(testing::AtLeast(1));
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");
  RCConnectionWrapper* wrapper_ptr = wrapper.get();
  addWrapperToHostMap(wrapper_ptr, "192.168.1.1");
  pushConnectionWrapper(std::move(wrapper));

  wrapper_ptr->connect("test-tenant", "test-cluster", "test-node");

  EXPECT_TRUE(getConnectionWrappers().empty());
  EXPECT_EQ(counts.cancels, 1);
  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

// A failure outcome with no failure_reason (e.g., default-constructed HandshakeOutcome{}) must
// record the "unknown" failure stat rather than dereferencing an empty optional.
TEST_F(RCConnectionWrapperTest, OnHandshakeDoneWithoutFailureReasonRecordsUnknownStat) {
  setupThreadLocalSlot();
  addHostConnectionInfo("192.168.1.1", "test-cluster", 1);

  auto mock_connection = setupMockConnection();
  auto mock_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto wrapper = std::make_unique<RCConnectionWrapper>(*io_handle_, std::move(mock_connection),
                                                       mock_host, "test-cluster", "test-conn-id");
  RCConnectionWrapper* wrapper_ptr = wrapper.get();
  addWrapperToHostMap(wrapper_ptr, "192.168.1.1");
  pushConnectionWrapper(std::move(wrapper));

  auto& stats_scope = extension_->getStatsScope();
  Stats::StatNameManagedStorage stat_storage("reverse_connections.handshake",
                                             stats_scope.symbolTable());
  Stats::StatNameTagVector tags;
  Stats::StatNameManagedStorage worker_key("worker", stats_scope.symbolTable());
  Stats::StatNameManagedStorage worker_val("worker_0", stats_scope.symbolTable());
  tags.push_back({worker_key.statName(), worker_val.statName()});
  Stats::StatNameManagedStorage cluster_key("cluster", stats_scope.symbolTable());
  Stats::StatNameManagedStorage cluster_val("test-cluster", stats_scope.symbolTable());
  tags.push_back({cluster_key.statName(), cluster_val.statName()});
  Stats::StatNameManagedStorage result_key("result", stats_scope.symbolTable());
  Stats::StatNameManagedStorage result_val("failed", stats_scope.symbolTable());
  tags.push_back({result_key.statName(), result_val.statName()});
  Stats::StatNameManagedStorage reason_key("failure_reason", stats_scope.symbolTable());
  Stats::StatNameManagedStorage reason_val("unknown", stats_scope.symbolTable());
  tags.push_back({reason_key.statName(), reason_val.statName()});
  auto& unknown_counter =
      Stats::Utility::counterFromStatNames(stats_scope, {stat_storage.statName()}, tags);
  const uint64_t initial_unknown = unknown_counter.value();

  wrapper_ptr->onHandshakeDone(HandshakeOutcome{}, std::nullopt);
  EXPECT_EQ(unknown_counter.value(), initial_unknown + 1);
  while (!dispatcher_.to_delete_.empty()) {
    dispatcher_.to_delete_.pop_front();
  }
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
