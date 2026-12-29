#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <vector>

#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/router/string_accessor.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/network/socket_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/downstream_reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_connection_io_handle.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator.h"
#include "source/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/reverse_tunnel_initiator_extension.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Invoke;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// Base test class for ReverseConnectionIOHandle (minimal version for
// DownstreamReverseConnectionIOHandleTest)
class ReverseConnectionIOHandleTestBase : public testing::Test {
protected:
  ReverseConnectionIOHandleTestBase() {
    // Set up the stats scope.
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));

    // Set up the mock context.
    EXPECT_CALL(context_, threadLocal()).WillRepeatedly(ReturnRef(thread_local_));
    EXPECT_CALL(context_, scope()).WillRepeatedly(ReturnRef(*stats_scope_));
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(ReturnRef(cluster_manager_));

    // Create the socket interface.
    socket_interface_ = std::make_unique<ReverseTunnelInitiator>();

    // Create the extension.
    extension_ = std::make_unique<ReverseTunnelInitiatorExtension>(context_, config_);

    // Set up mock dispatcher with default expectations.
    EXPECT_CALL(dispatcher_, createTimer_(_))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockTimer>>());
    EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, _))
        .WillRepeatedly(testing::ReturnNew<NiceMock<Event::MockFileEvent>>());
  }

  void TearDown() override {
    io_handle_.reset();
    extension_.reset();
    socket_interface_.reset();
  }

  // Helper to create a ReverseConnectionIOHandle with specified configuration.
  std::unique_ptr<ReverseConnectionIOHandle>
  createTestIOHandle(const ReverseConnectionSocketConfig& config) {
    // Create a test socket file descriptor.
    int test_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(test_fd, 0);

    // Create the IO handle.
    return std::make_unique<ReverseConnectionIOHandle>(test_fd, config, cluster_manager_,
                                                       *extension_, *stats_scope_);
  }

  // Helper to create a default test configuration.
  ReverseConnectionSocketConfig createDefaultTestConfig() {
    ReverseConnectionSocketConfig config;
    config.src_cluster_id = "test-cluster";
    config.src_node_id = "test-node";
    config.enable_circuit_breaker = true;
    config.remote_clusters.push_back(RemoteClusterConnectionConfig("remote-cluster", 2));
    return config;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};

  envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
      DownstreamReverseConnectionSocketInterface config_;

  std::unique_ptr<ReverseTunnelInitiator> socket_interface_;
  std::unique_ptr<ReverseTunnelInitiatorExtension> extension_;
  std::unique_ptr<ReverseConnectionIOHandle> io_handle_;

  // Mock cluster manager.
  NiceMock<Upstream::MockClusterManager> cluster_manager_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  // Mock socket for testing.
  std::unique_ptr<Network::ConnectionSocket> mock_socket_;
};

/**
 * Test class for DownstreamReverseConnectionIOHandle.
 */
class DownstreamReverseConnectionIOHandleTest : public ReverseConnectionIOHandleTestBase {
protected:
  void SetUp() override {
    ReverseConnectionIOHandleTestBase::SetUp();

    // Initialize io_handle_ for testing.
    auto config = createDefaultTestConfig();
    io_handle_ = createTestIOHandle(config);
    EXPECT_NE(io_handle_, nullptr);

    // Create a mock socket for testing.
    mock_socket_ = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle_unique = std::make_unique<NiceMock<Network::MockIoHandle>>();
    mock_io_handle_ = mock_io_handle_unique.get();

    // Set up basic mock expectations.
    EXPECT_CALL(*mock_io_handle_, fdDoNotUse()).WillRepeatedly(Return(42)); // Arbitrary FD
    EXPECT_CALL(*mock_socket_, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_));
  }

  void TearDown() override {
    mock_socket_.reset();
    ReverseConnectionIOHandleTestBase::TearDown();
  }

  // Helper to create a DownstreamReverseConnectionIOHandle.
  std::unique_ptr<DownstreamReverseConnectionIOHandle>
  createHandle(ReverseConnectionIOHandle* parent = nullptr,
               const std::string& connection_key = "test_connection_key",
               uint64_t connection_id = 0) {
    // Create a new mock socket for each handle to avoid releasing the shared one.
    auto new_mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto new_mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();

    // Store the raw pointer before moving
    mock_io_handle_ = new_mock_io_handle.get();

    // Set up basic mock expectations.
    EXPECT_CALL(*mock_io_handle_, fdDoNotUse()).WillRepeatedly(Return(42)); // Arbitrary FD
    EXPECT_CALL(*new_mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle_));

    auto socket_ptr = std::unique_ptr<Network::ConnectionSocket>(new_mock_socket.release());
    return std::make_unique<DownstreamReverseConnectionIOHandle>(std::move(socket_ptr), parent,
                                                                 connection_key, connection_id);
  }

  // Register a tunnel key on the parent so terminal cleanup has something to drop.
  void registerParentHostKey(const std::string& host, const std::string& cluster,
                             const std::string& key) {
    ReverseConnectionIOHandle::HostConnectionInfo info(host, cluster, 1, dispatcher_);
    info.connection_keys.insert(key);
    io_handle_->host_to_conn_info_map_.insert_or_assign(host, std::move(info));
  }

  bool parentHostHasKey(const std::string& host, const std::string& key) const {
    auto it = io_handle_->host_to_conn_info_map_.find(host);
    return it != io_handle_->host_to_conn_info_map_.end() &&
           it->second.connection_keys.contains(key);
  }

  // Test fixtures.
  std::unique_ptr<NiceMock<Network::MockConnectionSocket>> mock_socket_;
  NiceMock<Network::MockIoHandle>* mock_io_handle_; // Raw pointer, managed by socket
};

// Test constructor and destructor.
TEST_F(DownstreamReverseConnectionIOHandleTest, Setup) {
  // Test constructor with parent.
  {
    auto handle = createHandle(io_handle_.get(), "test_key_1");
    EXPECT_NE(handle, nullptr);
    EXPECT_FALSE(handle->listenerStopped());
    // Test fdDoNotUse() before any other operations.
    EXPECT_EQ(handle->fdDoNotUse(), 42);
  } // Destructor called here

  // Test constructor without parent.
  {
    auto handle = createHandle(nullptr, "test_key_2");
    EXPECT_NE(handle, nullptr);
    EXPECT_FALSE(handle->listenerStopped());
    // Test fdDoNotUse() before any other operations.
    EXPECT_EQ(handle->fdDoNotUse(), 42);
  } // Destructor called here
}

// When the parent ReverseConnectionIOHandle is destroyed first, it detaches its still-live children
// so surviving drain/close notifications are no-ops instead of using a dangling parent pointer.
TEST_F(DownstreamReverseConnectionIOHandleTest, ParentTeardownDetachesChild) {
  auto child = createHandle(io_handle_.get(), "detach_key");
  EXPECT_FALSE(child->listenerStopped());

  // Destroying the parent runs cleanup(), which detaches its registered children.
  io_handle_.reset();
  EXPECT_TRUE(child->listenerStopped());

  // Drain, connectionInfo, and close must not crash after detach (parent back-pointer is null).
  EXPECT_EQ(child->connectionInfo(), "test-node:test-cluster:");
  child->markTunnelDrainingAndDialReplacement();
  EXPECT_EQ(child->close().err_, nullptr);

  // A handle constructed without a parent must also report connectionInfo() safely.
  auto orphan = createHandle(nullptr, "no_parent_key");
  EXPECT_TRUE(orphan->connectionInfo().empty());
}

// Test close() method and all edge cases.
TEST_F(DownstreamReverseConnectionIOHandleTest, CloseMethod) {
  // Test with parent - should notify parent and reset socket.
  {
    auto handle = createHandle(io_handle_.get(), "test_key");

    // Verify that parent is set correctly.
    EXPECT_NE(io_handle_.get(), nullptr);

    // First close - should notify parent and reset owned_socket.
    auto result1 = handle->close();
    EXPECT_EQ(result1.err_, nullptr);
    EXPECT_ENVOY_BUG(handle->activateFileEvents(0), "Null file_event_");

    // Second close - should return immediately without notifying parent (fd < 0).
    auto result2 = handle->close();
    EXPECT_EQ(result2.err_, nullptr);
    EXPECT_ENVOY_BUG(handle->activateFileEvents(0), "Null file_event_");
  }
}

// A handle disposed without an explicit close(), as a listener filter timeout or rejection does,
// still runs the terminal cleanup so the parent drops the tunnel key and redials.
TEST_F(DownstreamReverseConnectionIOHandleTest, DestructorRunsTerminalCleanup) {
  const std::string connection_key = "destructor_key";
  registerParentHostKey("192.168.1.1", "test-cluster", connection_key);
  ASSERT_TRUE(parentHostHasKey("192.168.1.1", connection_key));

  // Destroy the handle without calling close().
  {
    auto handle = createHandle(io_handle_.get(), connection_key);
  }

  EXPECT_FALSE(parentHostHasKey("192.168.1.1", connection_key));
}

// Test getSocket() method.
TEST_F(DownstreamReverseConnectionIOHandleTest, GetSocket) {
  auto handle = createHandle(io_handle_.get(), "test_key");

  // Test getSocket() returns the owned socket.
  const auto& socket = handle->getSocket();
  EXPECT_NE(&socket, nullptr);

  // Test getSocket() works on const object.
  const auto const_handle = createHandle(io_handle_.get(), "test_key");
  const auto& const_socket = const_handle->getSocket();
  EXPECT_NE(&const_socket, nullptr);

  // Test that getSocket() works before close() is called.
  EXPECT_EQ(handle->fdDoNotUse(), 42);
}

TEST_F(DownstreamReverseConnectionIOHandleTest, OnPingMessageWritesRpingToSocket) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

  auto* io_handle_ptr = mock_io_handle.release();
  mock_socket->io_handle_.reset(io_handle_ptr);

  auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket_ptr), io_handle_.get(), "test_ping_key", /*connection_id=*/1);

  handle->onPingMessage();

  const std::string expected = std::string(ReverseConnectionUtility::PING_MESSAGE);
  char peer_buffer[16];
  const ssize_t read_bytes = read(fds[1], peer_buffer, sizeof(peer_buffer));
  ASSERT_EQ(read_bytes, static_cast<ssize_t>(expected.size()));
  EXPECT_EQ(std::string(peer_buffer, read_bytes), expected);

  close(fds[1]);
}

// Test read() method with real socket pairs to validate RPING handling.
TEST_F(DownstreamReverseConnectionIOHandleTest, ReadRpingEchoScenarios) {
  const std::string rping_msg = std::string(ReverseConnectionUtility::PING_MESSAGE);

  // A complete RPING message should be echoed and drained.
  {
    // Create a socket pair.
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    // Create a mock socket with real file descriptor
    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    // Store the io handle in the socket.
    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    // Create handle with the socket.
    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key", /*connection_id=*/1);

    // Write RPING to the other end of the socket pair.
    ssize_t written = write(fds[1], rping_msg.data(), rping_msg.size());
    ASSERT_EQ(written, static_cast<ssize_t>(rping_msg.size()));

    // Read should process RPING and return the size (indicating RPING was handled).
    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, rping_msg.size());
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer.length(), 0); // RPING should be drained.

    // Verify RPING echo was sent back.
    char echo_buffer[10];
    ssize_t echo_read = read(fds[1], echo_buffer, sizeof(echo_buffer));
    EXPECT_EQ(echo_read, static_cast<ssize_t>(rping_msg.size()));
    EXPECT_EQ(std::string(echo_buffer, echo_read), rping_msg);

    close(fds[1]);
  }

  // When RPING is followed by application data, echo RPING, keep application data,
  // and disable echo.
  {
    // Create another socket pair.
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key2", /*connection_id=*/2);

    const std::string app_data = "GET /path HTTP/1.1\r\n";
    const std::string combined = rping_msg + app_data;

    // Write combined data to socket.
    ssize_t written = write(fds[1], combined.data(), combined.size());
    ASSERT_EQ(written, static_cast<ssize_t>(combined.size()));

    // Read should process RPING and return only app data size.
    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, app_data.size()); // Only app data size
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer.toString(), app_data); // Only app data remains

    // Verify RPING echo was sent back.
    char echo_buffer[10];
    ssize_t echo_read = read(fds[1], echo_buffer, sizeof(echo_buffer));
    EXPECT_EQ(echo_read, static_cast<ssize_t>(rping_msg.size()));
    EXPECT_EQ(std::string(echo_buffer, echo_read), rping_msg);

    close(fds[1]);
  }

  // Non-RPING data should disable echo and pass through.
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key3", /*connection_id=*/3);

    const std::string http_data = "GET /path HTTP/1.1\r\n";

    // Write HTTP data to socket.
    ssize_t written = write(fds[1], http_data.data(), http_data.size());
    ASSERT_EQ(written, static_cast<ssize_t>(http_data.size()));

    // Read should return all HTTP data without processing.
    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, http_data.size());
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer.toString(), http_data);

    // Verify no echo was sent back.
    char echo_buffer[10];
    // Set socket to non-blocking to avoid hanging.
    int flags = fcntl(fds[1], F_GETFL, 0);
    fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
    ssize_t echo_read = read(fds[1], echo_buffer, sizeof(echo_buffer));
    EXPECT_EQ(echo_read, -1);
    EXPECT_EQ(errno, EAGAIN); // No data available

    close(fds[1]);
  }
}

// Bytes the responder coalesced with the handshake response are replayed before the socket on the
// read() path, then the handle falls through to the socket in order.
TEST_F(DownstreamReverseConnectionIOHandleTest, ResidualBytesServedBeforeSocketRead) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
  auto* io_handle_ptr = mock_io_handle.release();
  mock_socket->io_handle_.reset(io_handle_ptr);
  auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());

  const std::string preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  auto residual = std::make_unique<Buffer::OwnedImpl>();
  residual->add(preface);
  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket_ptr), io_handle_.get(), "test_key", /*connection_id=*/1,
      std::move(residual));

  // The first read returns the residual preface rather than touching the socket.
  Buffer::OwnedImpl buffer;
  auto result = handle->read(buffer, std::nullopt);
  EXPECT_EQ(result.err_, nullptr);
  EXPECT_EQ(result.return_value_, preface.size());
  EXPECT_EQ(buffer.toString(), preface);

  // The next read falls through to the socket.
  const std::string socket_data = "application bytes";
  ASSERT_EQ(write(fds[1], socket_data.data(), socket_data.size()),
            static_cast<ssize_t>(socket_data.size()));
  Buffer::OwnedImpl buffer2;
  auto result2 = handle->read(buffer2, std::nullopt);
  EXPECT_EQ(result2.err_, nullptr);
  EXPECT_EQ(buffer2.toString(), socket_data);

  close(fds[1]);
}

// Residual bytes raise a read event although the socket itself has nothing to read, each time read
// events are enabled and until the bytes are consumed.
TEST_F(DownstreamReverseConnectionIOHandleTest, ResidualBytesRaiseReadEvent) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  auto socket = std::make_unique<Network::ConnectionSocketImpl>(
      std::make_unique<Network::IoSocketHandleImpl>(fds[0]), nullptr, nullptr);
  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket), io_handle_.get(), "test_key", /*connection_id=*/1,
      std::make_unique<Buffer::OwnedImpl>("residual"));

  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");
  uint32_t read_events = 0;
  handle->initializeFileEvent(
      *dispatcher,
      [&read_events](uint32_t events) {
        read_events += (events & Event::FileReadyType::Read) ? 1 : 0;
        return absl::OkStatus();
      },
      Event::PlatformDefaultTriggerType, Event::FileReadyType::Read);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(read_events, 1);

  handle->enableFileEvents(Event::FileReadyType::Write);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(read_events, 1);

  handle->enableFileEvents(Event::FileReadyType::Read);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(read_events, 2);

  Buffer::OwnedImpl buffer;
  EXPECT_TRUE(handle->read(buffer, std::nullopt).ok());
  EXPECT_EQ(buffer.toString(), "residual");
  handle->enableFileEvents(Event::FileReadyType::Read);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(read_events, 2);

  handle.reset();
  close(fds[1]);
}

// The TLS read path (readv) also replays the residual before the socket, draining it across calls
// when the caller slice is smaller than the residual.
TEST_F(DownstreamReverseConnectionIOHandleTest, ResidualBytesServedBeforeSocketReadv) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));
  auto* io_handle_ptr = mock_io_handle.release();
  mock_socket->io_handle_.reset(io_handle_ptr);
  auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());

  const std::string preface = "PRI * HTTP/2.0\r\n\r\n";
  auto residual = std::make_unique<Buffer::OwnedImpl>();
  residual->add(preface);
  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(socket_ptr), io_handle_.get(), "test_key", /*connection_id=*/2,
      std::move(residual));

  // A small slice drains the residual across multiple calls, preserving order.
  std::string assembled;
  char scratch[8];
  while (assembled.size() < preface.size()) {
    Buffer::RawSlice slice{scratch, sizeof(scratch)};
    auto result = handle->readv(sizeof(scratch), &slice, 1);
    ASSERT_EQ(result.err_, nullptr);
    ASSERT_GT(result.return_value_, 0);
    assembled.append(scratch, result.return_value_);
  }
  EXPECT_EQ(assembled, preface);

  close(fds[1]);
}

// Test read() method with partial data handling using real sockets.
TEST_F(DownstreamReverseConnectionIOHandleTest, ReadPartialDataAndStateTransitions) {
  const std::string rping_msg = std::string(ReverseConnectionUtility::PING_MESSAGE);

  // A partial RPING should pass through and wait for more data.
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key", /*connection_id=*/1);

    // Write partial RPING (first 3 bytes).
    const std::string partial_rping = rping_msg.substr(0, 3);
    ssize_t written = write(fds[1], partial_rping.data(), partial_rping.size());
    ASSERT_EQ(written, static_cast<ssize_t>(partial_rping.size()));

    // Read should return the partial data as-is.
    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, 3);
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer.toString(), partial_rping);

    close(fds[1]);
  }

  // Non-RPING data should disable echo permanently.
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key2", /*connection_id=*/2);

    const std::string http_data = "GET /path";

    // Write HTTP data.
    ssize_t written = write(fds[1], http_data.data(), http_data.size());
    ASSERT_EQ(written, static_cast<ssize_t>(http_data.size()));

    // Read should return HTTP data and disable echo.
    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, http_data.size());
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer.toString(), http_data);

    // Verify no echo was sent.
    char echo_buffer[10];
    int flags = fcntl(fds[1], F_GETFL, 0);
    fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
    ssize_t echo_read = read(fds[1], echo_buffer, sizeof(echo_buffer));
    EXPECT_EQ(echo_read, -1);
    EXPECT_EQ(errno, EAGAIN);

    close(fds[1]);
  }
}

// Test read() method in scenarios where echo is disabled.
TEST_F(DownstreamReverseConnectionIOHandleTest, ReadEchoDisabledAndErrorHandling) {
  const std::string rping_msg = std::string(ReverseConnectionUtility::PING_MESSAGE);

  // After echo is disabled, RPING should pass through without processing.
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key", /*connection_id=*/1);

    // First, disable echo by sending HTTP data.
    const std::string http_data = "HTTP/1.1";
    ssize_t written = write(fds[1], http_data.data(), http_data.size());
    ASSERT_EQ(written, static_cast<ssize_t>(http_data.size()));

    Buffer::OwnedImpl buffer1;
    handle->read(buffer1, std::nullopt);
    EXPECT_EQ(buffer1.toString(), http_data);

    // Now send RPING - it should pass through without echo.
    written = write(fds[1], rping_msg.data(), rping_msg.size());
    ASSERT_EQ(written, static_cast<ssize_t>(rping_msg.size()));

    Buffer::OwnedImpl buffer2;
    auto result = handle->read(buffer2, std::nullopt);

    EXPECT_EQ(result.return_value_, rping_msg.size());
    EXPECT_EQ(result.err_, nullptr);
    EXPECT_EQ(buffer2.toString(), rping_msg); // RPING data preserved

    // Verify no echo was sent.
    char echo_buffer[10];
    int flags = fcntl(fds[1], F_GETFL, 0);
    fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
    ssize_t echo_read = read(fds[1], echo_buffer, sizeof(echo_buffer));
    EXPECT_EQ(echo_read, -1);
    EXPECT_EQ(errno, EAGAIN);

    close(fds[1]);
  }

  // Test EOF scenario by closing the write end.
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto mock_io_handle = std::make_unique<Network::IoSocketHandleImpl>(fds[0]);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_io_handle));

    auto* io_handle_ptr = mock_io_handle.release();
    mock_socket->io_handle_.reset(io_handle_ptr);

    auto socket_ptr = Network::ConnectionSocketPtr(mock_socket.release());
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(socket_ptr), io_handle_.get(), "test_key2", /*connection_id=*/2);

    // Close write end to simulate EOF.
    close(fds[1]);

    Buffer::OwnedImpl buffer;
    auto result = handle->read(buffer, std::nullopt);

    EXPECT_EQ(result.return_value_, 0); // EOF
    EXPECT_EQ(result.err_, nullptr);    // No error, just EOF
    EXPECT_EQ(buffer.length(), 0);
  }
}

// Verify that close() + destructor results in exactly one FD close syscall.
TEST_F(DownstreamReverseConnectionIOHandleTest, CloseAndDestructorNoDoubleClose) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  os_fd_t target_fd = fds[0];

  NiceMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
  EXPECT_CALL(mock_os_syscalls, close(target_fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(target_fd);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));

  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(mock_socket), io_handle_.get(), "CloseAndDestructorNoDoubleClose",
      /*connection_id=*/7);
  handle->close();
  handle.reset();

  ::close(fds[1]);
}

// Verify that calling close() twice results in exactly one FD close.
TEST_F(DownstreamReverseConnectionIOHandleTest, DoubleCloseCallNoDoubleClose) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  os_fd_t target_fd = fds[0];

  NiceMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
  EXPECT_CALL(mock_os_syscalls, close(target_fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(target_fd);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));

  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(mock_socket), io_handle_.get(), "CloseAndDestructorNoDoubleClose",
      /*connection_id=*/7);
  handle->close();
  handle->close();
  handle.reset();

  ::close(fds[1]);
}

// Verify that calling close() twice results in exactly one FD close.
TEST_F(DownstreamReverseConnectionIOHandleTest, DoubleShutdownCallNoDoubleClose) {
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  os_fd_t target_fd = fds[0];

  NiceMock<Api::MockOsSysCalls> mock_os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
  EXPECT_CALL(mock_os_syscalls, close(target_fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(target_fd);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));

  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(mock_socket), io_handle_.get(), "CloseAndDestructorNoDoubleClose",
      /*connection_id=*/7);
  handle->shutdown(0);
  handle->shutdown(0);

  // After close(), owned_socket_ is null so shutdown() returns {0,0}.
  handle->close();
  auto result = handle->shutdown(0);
  EXPECT_EQ(result.return_value_, 0);
  EXPECT_EQ(result.errno_, 0);

  handle.reset();

  ::close(fds[1]);
}

TEST_F(DownstreamReverseConnectionIOHandleTest, MergeStateIntoSetsConnectionIdInFilterState) {
  auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(101);
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));

  auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
      std::move(mock_socket), io_handle_.get(), "550e8400-e29b-41d4-a716-446655440000",
      /*connection_id=*/7);

  envoy::config::core::v3::Metadata metadata;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  handle->mergeStateInto(metadata, filter_state);

  const auto* accessor = filter_state.getDataReadOnly<Router::StringAccessor>(
      "envoy.reverse_tunnel.initiator_connection_id");
  ASSERT_NE(accessor, nullptr);
  EXPECT_EQ(accessor->asString(), "550e8400-e29b-41d4-a716-446655440000");
}

TEST_F(DownstreamReverseConnectionIOHandleTest,
       MergeStateIntoSkipsEmptyKeyAndPreservesExistingEntry) {
  envoy::config::core::v3::Metadata metadata;

  // Empty connection_key_ must not populate filter state.
  {
    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(102);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(mock_socket), io_handle_.get(), "", /*connection_id=*/8);

    StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
    handle->mergeStateInto(metadata, filter_state);
    EXPECT_FALSE(filter_state.hasDataWithName("envoy.reverse_tunnel.initiator_connection_id"));
  }

  // Existing filter-state entry must not be overwritten.
  {
    auto mock_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    mock_socket->io_handle_ = std::make_unique<Network::IoSocketHandleImpl>(103);
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(ReturnRef(*mock_socket->io_handle_));
    auto handle = std::make_unique<DownstreamReverseConnectionIOHandle>(
        std::move(mock_socket), io_handle_.get(), "new-uuid", /*connection_id=*/9);

    StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
    filter_state.setData("envoy.reverse_tunnel.initiator_connection_id",
                         std::make_shared<Router::StringAccessorImpl>("existing-uuid"),
                         StreamInfo::FilterState::LifeSpan::Connection);
    handle->mergeStateInto(metadata, filter_state);

    const auto* accessor = filter_state.getDataReadOnly<Router::StringAccessor>(
        "envoy.reverse_tunnel.initiator_connection_id");
    ASSERT_NE(accessor, nullptr);
    EXPECT_EQ(accessor->asString(), "existing-uuid");
  }
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
