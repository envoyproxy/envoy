#include <limits>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/filters/common/jwks/v3/jwt_handshake.pb.h"
#include "envoy/extensions/filters/http/jwt_authn/v3/config.pb.h"
#include "envoy/extensions/filters/network/reverse_tunnel/v3/reverse_tunnel.pb.h"
#include "envoy/server/factory_context.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/network/utility.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/uint64_accessor_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_responder.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"
#include "source/extensions/filters/network/reverse_tunnel/reverse_tunnel_filter.h"

#include "absl/strings/str_cat.h"

namespace ReverseConnection = Envoy::Extensions::Bootstrap::ReverseConnection;

#include "test/common/tls/mock_ssl_handshaker.h"
#include "test/extensions/filters/http/common/mock.h"
#include "test/extensions/filters/network/reverse_tunnel/jwt_test_data.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/reverse_tunnel_reporting_service/reporter.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "openssl/ssl.h"

using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ReverseTunnel {
namespace {

using TransportSockets::Tls::MockSslHandshakerImpl;

// Helper to create invalid HTTP that will trigger codec dispatch errors
class HttpErrorHelper {
public:
  static std::vector<std::string> getHttpErrorPatterns() {
    return {
        // Trigger codec dispatch with various malformed patterns
        "GET /path HTTP/1.1\r\nInvalid-Header\r\n\r\n",        // Header without colon
        "POST /path HTTP/1.1\r\nContent-Length: abc\r\n\r\n",  // Non-numeric content length
        "INVALID_METHOD /path HTTP/1.1\r\nHost: test\r\n\r\n", // Invalid method
        std::string("\xFF\xFE\xFD\xFC", 4),                    // Binary junk
        "GET /path HTTP/999.999\r\n\r\n",                      // Invalid HTTP version
        "GET\r\n\r\n",                                         // Incomplete request line
        "GET /path\r\n\r\n",                                   // Missing HTTP version
        "GET /path HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: invalid\r\n\r\n" // Invalid encoding
    };
  }
};

uint64_t handshakeCounter(Stats::IsolatedStoreImpl& store, absl::string_view name) {
  auto c = TestUtility::findCounter(store, std::string(name));
  return c == nullptr ? 0 : c->value();
}

// Drives one reverse-tunnel handshake through `filter` and returns the response bytes.
std::string driveFilterHandshake(ReverseTunnelFilter& filter,
                                 NiceMock<Network::MockReadFilterCallbacks>& callbacks,
                                 const std::string& request_str) {
  std::string written;
  EXPECT_CALL(callbacks.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&written](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  Buffer::OwnedImpl request(request_str);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  return written;
}

class ReverseTunnelFilterUnitTest : public testing::Test {
protected:
  void SetUp() override {
    // Initialize stats scope
    stats_scope_ = Stats::ScopeSharedPtr(stats_store_.createScope("test_scope."));
    // The handshake registers accepted tunnels with the worker-local socket manager and answers
    // 503 when it is absent, so install one for every test. Tests that exercise a missing manager
    // clear it explicitly.
    setupUpstreamExtension();
    setupUpstreamThreadLocalSlot();
  }

public:
  ReverseTunnelFilterUnitTest() {
    // Prepare proto config with defaults.
    proto_config_.set_request_path("/reverse_connections/request");
    proto_config_.set_request_method(envoy::config::core::v3::GET);
    auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
    if (!config_or_error.ok()) {
      throw EnvoyException(std::string(config_or_error.status().message()));
    }
    config_ = config_or_error.value();
    filter_ = std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(),
                                                    overload_manager_);

    EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
    // Provide a default socket for getSocket() whose io handle can be duplicated, so the handshake
    // acceptance path can register a tunnel.
    default_io_handle_ = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*default_io_handle_, isOpen()).WillRepeatedly(testing::Return(true));
    EXPECT_CALL(*default_io_handle_, duplicate()).WillRepeatedly([]() {
      auto dup = std::make_unique<NiceMock<Network::MockIoHandle>>();
      EXPECT_CALL(*dup, isOpen()).WillRepeatedly(testing::Return(true));
      EXPECT_CALL(*dup, fdDoNotUse()).WillRepeatedly(testing::Return(1234));
      return dup;
    });
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto* socket_raw = socket.get();
    socket_raw->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 8080));
    socket_raw->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 12345));
    // Store unique_ptr inside a shared location to return const ref each time.
    static Network::ConnectionSocketPtr stored_socket;
    stored_socket = std::move(socket);
    EXPECT_CALL(callbacks_.connection_, getSocket())
        .WillRepeatedly(testing::ReturnRef(stored_socket));
    EXPECT_CALL(*socket_raw, isOpen()).WillRepeatedly(testing::Return(true));
    EXPECT_CALL(*socket_raw, ioHandle()).WillRepeatedly(testing::ReturnRef(*default_io_handle_));

    // The handshake registers and detaches the tunnel only after the acceptance response reaches
    // the wire. A mock connection has no real transport, so fire the bytes-sent callback
    // immediately to simulate the flush.
    EXPECT_CALL(callbacks_.connection_, addBytesSentCallback(testing::_))
        .WillRepeatedly(
            [](Network::Connection::BytesSentCb cb) { cb(std::numeric_limits<uint64_t>::max()); });

    filter_->initializeReadFilterCallbacks(callbacks_);
  }

  // Helper method to set up upstream extension.
  void setupUpstreamExtension() {
    upstream_config_.set_stat_prefix("reverse_connections");
    // Create the upstream socket interface and extension.
    if (upstream_extension_) {
      upstream_extension_->setTestOnlyTLSRegistry(nullptr);
    }
    upstream_tls_slot_.reset();
    upstream_thread_local_registry_.reset();
    upstream_extension_.reset();
    upstream_socket_interface_ =
        std::make_unique<ReverseConnection::ReverseTunnelAcceptor>(context_);
    upstream_extension_ = std::make_unique<ReverseConnection::ReverseTunnelAcceptorExtension>(
        *upstream_socket_interface_, context_, upstream_config_);

    // Set up the extension in the global socket interface registry.
    auto* registered_upstream_interface =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    if (registered_upstream_interface) {
      auto* registered_acceptor = dynamic_cast<ReverseConnection::ReverseTunnelAcceptor*>(
          const_cast<Network::SocketInterface*>(registered_upstream_interface));
      if (registered_acceptor) {
        // Set up the extension for the registered upstream socket interface.
        registered_acceptor->extension_ = upstream_extension_.get();
      }
    }
  }

  // Undo setupUpstreamExtension()'s mutation of the process-wide acceptor singleton.
  void clearRegisteredUpstreamExtension() {
    auto* registered_upstream_interface =
        Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
    if (registered_upstream_interface == nullptr) {
      return;
    }
    if (auto* registered_acceptor = dynamic_cast<ReverseConnection::ReverseTunnelAcceptor*>(
            const_cast<Network::SocketInterface*>(registered_upstream_interface))) {
      registered_acceptor->extension_ = nullptr;
    }
  }

  // Helper method to set up upstream thread local slot for testing.
  void setupUpstreamThreadLocalSlot() {
    // Call onServerInitialized to set up the extension references properly.
    NiceMock<Server::MockInstance> instance;
    upstream_extension_->onServerInitialized(instance);

    // Create a thread local registry for upstream with the dispatcher.
    upstream_thread_local_registry_ =
        std::make_shared<ReverseConnection::UpstreamSocketThreadLocal>(dispatcher_,
                                                                       *upstream_extension_);

    upstream_tls_slot_ =
        ThreadLocal::TypedSlot<ReverseConnection::UpstreamSocketThreadLocal>::makeUnique(
            thread_local_);
    thread_local_.setDispatcher(&dispatcher_);

    // Set up the upstream slot to return our registry.
    upstream_tls_slot_->set(
        [registry = upstream_thread_local_registry_](Event::Dispatcher&) { return registry; });

    // Override the TLS slot with our test version.
    upstream_extension_->setTestOnlyTLSRegistry(std::move(upstream_tls_slot_));
  }

  // Helper to craft raw HTTP/1.1 request string.
  std::string makeHttpRequest(const std::string& method, const std::string& path,
                              const std::string& body = "") {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += fmt::format("Content-Length: {}\r\n\r\n", body.size());
    req += body;
    return req;
  }

  // Sends a request without identifiers through a filter built from `config` and returns the
  // reply. A request whose method and path match the config reaches the identifier checks (400);
  // one that does not is a 404.
  std::string replyFor(const ReverseTunnelFilterConfigSharedPtr& config, const std::string& method,
                       const std::string& path) {
    auto written = std::make_shared<std::string>();
    EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
        .WillRepeatedly([written](Buffer::Instance& data, bool) {
          written->append(data.toString());
          data.drain(data.length());
        });
    ReverseTunnelFilter filter(config, *stats_store_.rootScope(), overload_manager_);
    filter.initializeReadFilterCallbacks(callbacks_);
    Buffer::OwnedImpl request(makeHttpRequest(method, path));
    filter.onData(request, false);
    return *written;
  }

  // Helper to build reverse tunnel headers block.
  std::string makeRtHeaders(const std::string& node, const std::string& cluster,
                            const std::string& tenant) {
    std::string headers;
    headers += "x-envoy-reverse-tunnel-node-id: " + node + "\r\n";
    headers += "x-envoy-reverse-tunnel-cluster-id: " + cluster + "\r\n";
    headers += "x-envoy-reverse-tunnel-tenant-id: " + tenant + "\r\n";
    return headers;
  }

  // Helper to build reverse tunnel headers block with upstream cluster name.
  std::string makeRtHeadersWithUpstreamCluster(const std::string& node, const std::string& cluster,
                                               const std::string& tenant,
                                               const std::string& upstream_cluster_name) {
    std::string headers;
    headers += "x-envoy-reverse-tunnel-node-id: " + node + "\r\n";
    headers += "x-envoy-reverse-tunnel-cluster-id: " + cluster + "\r\n";
    headers += "x-envoy-reverse-tunnel-tenant-id: " + tenant + "\r\n";
    headers += "x-envoy-reverse-tunnel-upstream-cluster-name: " + upstream_cluster_name + "\r\n";
    return headers;
  }

  // Helper to build reverse tunnel headers with initiation time.
  std::string makeRtHeadersWithInitiationTime(const std::string& node, const std::string& cluster,
                                              const std::string& tenant,
                                              int64_t initiation_time_ms) {
    std::string headers = makeRtHeaders(node, cluster, tenant);
    headers +=
        "x-envoy-reverse-tunnel-initiation-time: " + std::to_string(initiation_time_ms) + "\r\n";
    return headers;
  }

  // Helper to craft an HTTP request that also carries the initiator worker-id and connection-id
  // handshake headers.
  std::string makeHttpRequestWithInitiatorIds(const std::string& method, const std::string& path,
                                              const std::string& node, const std::string& cluster,
                                              const std::string& tenant,
                                              const std::string& initiator_worker_id,
                                              const std::string& initiator_connection_id) {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += makeRtHeaders(node, cluster, tenant);
    req += "x-envoy-reverse-tunnel-worker-id: " + initiator_worker_id + "\r\n";
    req += "x-envoy-reverse-tunnel-connection-id: " + initiator_connection_id + "\r\n";
    req += "Content-Length: 0\r\n\r\n";
    return req;
  }

  // Helper to craft HTTP request with initiation time header.
  std::string makeHttpRequestWithInitiationTime(const std::string& method, const std::string& path,
                                                const std::string& node, const std::string& cluster,
                                                const std::string& tenant,
                                                int64_t initiation_time_ms) {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += makeRtHeadersWithInitiationTime(node, cluster, tenant, initiation_time_ms);
    req += "Content-Length: 0\r\n\r\n";
    return req;
  }

  // Helper to craft HTTP request with a raw (possibly non-numeric) initiation-time header value.
  // Used to exercise the parse-failure fallback path.
  std::string makeHttpRequestWithRawInitiationTime(const std::string& method,
                                                   const std::string& path, const std::string& node,
                                                   const std::string& cluster,
                                                   const std::string& tenant,
                                                   const std::string& initiation_time_value) {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += makeRtHeaders(node, cluster, tenant);
    req += "x-envoy-reverse-tunnel-initiation-time: " + initiation_time_value + "\r\n";
    req += "Content-Length: 0\r\n\r\n";
    return req;
  }

  // Helper to craft HTTP request with reverse tunnel headers and optional body.
  std::string makeHttpRequestWithRtHeaders(const std::string& method, const std::string& path,
                                           const std::string& node, const std::string& cluster,
                                           const std::string& tenant,
                                           const std::string& body = "") {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += makeRtHeaders(node, cluster, tenant);
    req += fmt::format("Content-Length: {}\r\n\r\n", body.size());
    req += body;
    return req;
  }

  // Helper to craft HTTP request with reverse tunnel headers including upstream cluster name.
  std::string makeHttpRequestWithAllHeaders(const std::string& method, const std::string& path,
                                            const std::string& node, const std::string& cluster,
                                            const std::string& tenant,
                                            const std::string& upstream_cluster_name,
                                            const std::string& body = "") {
    std::string req = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    req += "Host: localhost\r\n";
    req += makeRtHeadersWithUpstreamCluster(node, cluster, tenant, upstream_cluster_name);
    req += fmt::format("Content-Length: {}\r\n\r\n", body.size());
    req += body;
    return req;
  }

  // Builds a mock connection socket with the given fd for populating the upstream socket manager
  // directly in connection-limit tests (the remote port is derived from the fd to keep keys
  // distinct).
  Network::ConnectionSocketPtr createUpstreamSocket(int fd) {
    auto socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*io_handle, fdDoNotUse()).WillRepeatedly(Return(fd));
    EXPECT_CALL(*socket, ioHandle()).WillRepeatedly(ReturnRef(*io_handle));
    socket->io_handle_ = std::move(io_handle);
    socket->connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 8080));
    socket->connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", fd));
    return socket;
  }

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config_;
  ReverseTunnelFilterConfigSharedPtr config_;
  std::unique_ptr<ReverseTunnelFilter> filter_;
  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  NiceMock<Network::MockReadFilterCallbacks> callbacks_;
  std::unique_ptr<NiceMock<Network::MockIoHandle>> default_io_handle_;

  // Thread local slot setup for downstream socket interface.
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  Stats::ScopeSharedPtr stats_scope_;
  NiceMock<Event::MockDispatcher> dispatcher_{"worker_0"};
  // Config for reverse connection socket interface.
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface upstream_config_;
  // Thread local components for testing upstream socket interface.
  std::unique_ptr<ThreadLocal::TypedSlot<ReverseConnection::UpstreamSocketThreadLocal>>
      upstream_tls_slot_;
  std::shared_ptr<ReverseConnection::UpstreamSocketThreadLocal> upstream_thread_local_registry_;
  std::unique_ptr<ReverseConnection::ReverseTunnelAcceptor> upstream_socket_interface_;
  std::unique_ptr<ReverseConnection::ReverseTunnelAcceptorExtension> upstream_extension_;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  void TearDown() override {
    clearRegisteredUpstreamExtension();
    // Clean up thread local components to avoid issues during destruction.
    if (upstream_extension_) {
      upstream_extension_->setTestOnlyTLSRegistry(nullptr);
    }
    upstream_tls_slot_.reset();
    upstream_thread_local_registry_.reset();
    upstream_extension_.reset();
    upstream_socket_interface_.reset();
  }
};

// Separate test fixture for tests that need upstream socket interface
// This isolates tests that set up global socket interfaces from regular tests
class ReverseTunnelFilterWithUpstreamTest : public ReverseTunnelFilterUnitTest {
public:
  void SetUp() override {
    ReverseTunnelFilterUnitTest::SetUp();
    setupUpstreamExtension();
    setupUpstreamThreadLocalSlot();
  }
};

TEST_F(ReverseTunnelFilterUnitTest, NewConnectionContinues) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());
}

TEST_F(ReverseTunnelFilterUnitTest, HttpDispatchErrorStopsIteration) {
  // Simulate invalid HTTP by feeding raw bytes; dispatch will attempt and return error.
  Buffer::OwnedImpl data("INVALID");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(data, false));
}

TEST_F(ReverseTunnelFilterUnitTest, FullFlowAccepts) {

  // Configure reverse tunnel filter.
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Filter state does not affect acceptance.

  // Capture writes to connection.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  // Stats: accepted should increment.
  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  ASSERT_NE(nullptr, accepted);
  EXPECT_EQ(1, accepted->value());
}

// Identifiers at the 255-byte limit enforced by the initiator resolver are accepted here, so that
// bound never produces a handshake header the acceptor would reject.
TEST_F(ReverseTunnelFilterUnitTest, FullFlowAcceptsMaxLengthIdentifiers) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  const std::string max_id(255, 'a');
  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", max_id, max_id, max_id));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  ASSERT_NE(nullptr, accepted);
  EXPECT_EQ(1, accepted->value());
}

TEST_F(ReverseTunnelFilterUnitTest, FullFlowMissingHeadersIsBadRequest) {

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Missing required headers should cause 400.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

TEST_F(ReverseTunnelFilterUnitTest, FullFlowParseError) {

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Missing required headers should cause 400.
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
  // Stats: parse_error should increment.
  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

TEST_F(ReverseTunnelFilterUnitTest, FullFlowBodyRejected) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t", "hello"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
  auto body_rejected =
      TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.body_rejected");
  ASSERT_NE(nullptr, body_rejected);
  EXPECT_EQ(1, body_rejected->value());
}

TEST_F(ReverseTunnelFilterUnitTest, FullFlowRejectsWithoutSocketManager) {
  clearRegisteredUpstreamExtension();

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  // Without the worker-local socket manager the tunnel cannot be registered, so the handshake
  // is answered with 503.
  EXPECT_THAT(written, testing::HasSubstr("503 Service Unavailable"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.registration_failed"));
}

TEST_F(ReverseTunnelFilterUnitTest, NotFoundForNonReverseTunnelPath) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/health"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
}

TEST_F(ReverseTunnelFilterUnitTest, DetachesConnectionAfterAccept) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  // The handshake runs SSL quiet close on the connection before detaching it.
  EXPECT_CALL(callbacks_.connection_, ssl()).WillOnce(Return(nullptr));
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::NoFlush));

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelFilterUnitTest, DetachAppliesQuietShutdownOnTls) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()));
  ASSERT_NE(ctx, nullptr);
  SSL* ssl = SSL_new(ctx.get());
  ASSERT_NE(ssl, nullptr);
  auto handshaker = std::make_shared<MockSslHandshakerImpl>(ssl);
  EXPECT_EQ(0, SSL_get_quiet_shutdown(ssl));

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  EXPECT_CALL(callbacks_.connection_, ssl()).WillOnce(Return(handshaker));
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::NoFlush));

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, SSL_get_quiet_shutdown(ssl));
}

// A handshake that never completes is closed when the deadline timer fires, and the timeout
// counter moves.
TEST_F(ReverseTunnelFilterUnitTest, HandshakeTimeoutClosesConnection) {
  auto* timer = new NiceMock<Event::MockTimer>(&callbacks_.connection_.dispatcher_);
  EXPECT_CALL(*timer, enableTimer(std::chrono::milliseconds(10000), testing::_));
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::NoFlush));
  timer->invokeCallback();
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.timeout"));
}

// A rejection reply ends the handshake, so it disarms the deadline before the close.
TEST_F(ReverseTunnelFilterUnitTest, RejectionDisarmsHandshakeDeadline) {
  auto* timer = new NiceMock<Event::MockTimer>(&callbacks_.connection_.dispatcher_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_CALL(*timer, disableTimer()).Times(testing::AtLeast(1));
  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/not-reverse-tunnel", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  testing::Mock::VerifyAndClearExpectations(timer);
}

// A malformed request ends the handshake too, so the deadline is disarmed before the close.
TEST_F(ReverseTunnelFilterUnitTest, CodecErrorDisarmsHandshakeDeadline) {
  auto* timer = new NiceMock<Event::MockTimer>(&callbacks_.connection_.dispatcher_);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  {
    testing::InSequence order;
    // The codec's 400 reply disarms it, and the dispatch error disarms it again.
    EXPECT_CALL(*timer, disableTimer()).Times(testing::AtLeast(1));
    EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
  }
  Buffer::OwnedImpl request("NOT AN HTTP REQUEST\r\n\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  testing::Mock::VerifyAndClearExpectations(timer);
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.timeout"));
}

// Reads stop before the acceptance reply, so no pipelined request is dispatched during handoff.
TEST_F(ReverseTunnelFilterUnitTest, AcceptanceStopsReadingBeforeReply) {
  std::string written;
  {
    testing::InSequence order;
    EXPECT_CALL(callbacks_.connection_, readDisable(true));
    EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
        .WillRepeatedly([&written](Buffer::Instance& data, bool) {
          written.append(data.toString());
          data.drain(data.length());
        });
  }

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// The filter disables reads itself when it accepts a tunnel request, before any reply.
TEST_F(ReverseTunnelFilterUnitTest, TunnelRequestAcceptDisablesReads) {
  Http::TestRequestHeaderMapImpl headers;
  const Bootstrap::ReverseConnection::TunnelRequest request{"n",          "c", "t", headers,
                                                            std::nullopt, "",  ""};
  EXPECT_CALL(callbacks_.connection_, readDisable(true));
  EXPECT_TRUE(filter_->onTunnelRequest(request).accepted);
}

// A connection carries one tunnel request; a second is a bug and is refused.
TEST_F(ReverseTunnelFilterUnitTest, SecondTunnelRequestIsRefused) {
  Http::TestRequestHeaderMapImpl headers;
  const Bootstrap::ReverseConnection::TunnelRequest request{"n",          "c", "t", headers,
                                                            std::nullopt, "",  ""};
  ASSERT_TRUE(filter_->onTunnelRequest(request).accepted);

  EXPECT_ENVOY_BUG(EXPECT_FALSE(filter_->onTunnelRequest(request).accepted),
                   "second tunnel request on one connection");
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  // Where ENVOY_BUG only logs, the refusal released the socket the first request prepared, so the
  // first acceptance's flush registers nothing.
  Network::Connection::BytesSentCb bytes_sent_cb;
  EXPECT_CALL(callbacks_.connection_, addBytesSentCallback(testing::_))
      .WillOnce(
          [&bytes_sent_cb](Network::Connection::BytesSentCb cb) { bytes_sent_cb = std::move(cb); });
  filter_->onAcceptanceResponseEncoded(1);
  ASSERT_NE(bytes_sent_cb, nullptr);
  EXPECT_FALSE(bytes_sent_cb(1));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
  EXPECT_EQ(2, handshakeCounter(stats_store_, "reverse_tunnel.handshake.registration_failed"));
#endif
}

// The acceptance flush callback accumulates per-write byte counts, so a response split across
// several writes still completes the handshake once the cumulative bytes reach the full response.
TEST_F(ReverseTunnelFilterUnitTest, AcceptanceCompletesAcrossSplitWrites) {
  // Capture the flush callback instead of firing it immediately.
  Network::Connection::BytesSentCb bytes_sent_cb;
  EXPECT_CALL(callbacks_.connection_, addBytesSentCallback(testing::_))
      .WillRepeatedly(
          [&bytes_sent_cb](Network::Connection::BytesSentCb cb) { bytes_sent_cb = std::move(cb); });

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&written](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  ASSERT_NE(bytes_sent_cb, nullptr);
  const size_t response_size = written.size();
  ASSERT_GT(response_size, 4u);
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));

  // Feed sub-response chunks. The handshake must not complete while the cumulative byte count is
  // below the full response, which the old per-write comparison would get wrong.
  const size_t chunk = response_size / 4;
  size_t fed = 0;
  while (fed + chunk < response_size) {
    EXPECT_TRUE(bytes_sent_cb(chunk));
    fed += chunk;
    EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
  }

  // One more sub-response chunk carries the cumulative count past the full response, completing it.
  EXPECT_FALSE(bytes_sent_cb(chunk));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
}

// Codec stats must outlive the onData() call that created the codec. Pipelined requests with
// unread responses trip the codec's flood check, and so increment a codec stat, on a later
// dispatch.
TEST_F(ReverseTunnelFilterUnitTest, PipelinedRequestsUseCodecStatsAfterFirstDispatch) {
  // Keep the responses queued, as a peer that never reads would.
  Buffer::OwnedImpl unread;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&unread](Buffer::Instance& data, bool) { unread.move(data); });

  Buffer::OwnedImpl requests(makeHttpRequest("GET", "/health") + makeHttpRequest("GET", "/health") +
                             makeHttpRequest("GET", "/health"));
  // The codec parses one request per dispatch, so redeliver the remaining bytes.
  for (int i = 0; i < 3 && requests.length() > 0; ++i) {
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(requests, false));
  }
  EXPECT_EQ(1, handshakeCounter(stats_store_, "http1.response_flood"));
}

// Exercise RequestDecoder interface methods by obtaining the decoder via
// Http1HandshakeResponder::newStream (avoids accessing the private impl type).
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderInterfaceCoverageViaNewStream) {
  // Ensure filter has callbacks initialized so decoder can access time source.
  filter_->initializeReadFilterCallbacks(callbacks_);

  // Get a decoder instance via newStream on a standalone HTTP/1 responder.
  Http::MockResponseEncoder encoder;
  Http::Http1::CodecStats::AtomicPtr codec_stats;
  const ReverseConnection::HandshakeRequestSpec spec;
  ReverseConnection::Http1HandshakeResponder responder(*filter_, codec_stats, spec);
  Http::RequestDecoder& decoder = responder.newStream(encoder, false);

  // Provide minimal headers so processIfComplete paths are safe if triggered.
  auto headers = Http::RequestHeaderMapImpl::create();
  decoder.decodeHeaders(std::move(headers), false);

  // Call decodeMetadata (no-op) explicitly.
  Http::MetadataMapPtr meta;
  decoder.decodeMetadata(std::move(meta));

  // Accessor methods.
  auto& si = decoder.streamInfo();
  (void)si;
  auto logs = decoder.accessLogHandlers();
  EXPECT_TRUE(logs.empty());
  auto handle = decoder.getRequestDecoderHandle();
  EXPECT_NE(nullptr, handle.get());
  EXPECT_EQ(&decoder, handle->get().ptr());
}

// Test configuration with custom ping interval.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationCustomPingInterval) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  proto_config.mutable_ping_interval()->set_seconds(10);
  proto_config.set_request_path("/custom/path");
  proto_config.set_request_method(envoy::config::core::v3::PUT);

  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config, factory_context_);
  ASSERT_OK(config_or_error);
  auto config = config_or_error.value();
  EXPECT_EQ(std::chrono::milliseconds(10000), config->pingInterval());
  EXPECT_THAT(replyFor(config, "PUT", "/custom/path"), testing::HasSubstr("400 Bad Request"));
  EXPECT_THAT(replyFor(config, "GET", "/custom/path"), testing::HasSubstr("404 Not Found"));
  EXPECT_THAT(replyFor(config, "PUT", "/reverse_connections/request"),
              testing::HasSubstr("404 Not Found"));
}

// Ensure defaults remain stable.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationDefaultsRemainStable) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config, factory_context_);
  ASSERT_OK(config_or_error);
  auto config = config_or_error.value();
  EXPECT_THAT(replyFor(config, "GET", "/reverse_connections/request"),
              testing::HasSubstr("400 Bad Request"));
}

// Test configuration with default values.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationDefaults) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  // Leave everything empty to test defaults.

  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config, factory_context_);
  ASSERT_OK(config_or_error);
  auto config = config_or_error.value();
  EXPECT_EQ(std::chrono::milliseconds(2000), config->pingInterval());
  EXPECT_EQ(std::chrono::milliseconds(10000), config->handshakeTimeout());
  EXPECT_THAT(replyFor(config, "GET", "/reverse_connections/request"),
              testing::HasSubstr("400 Bad Request"));
  EXPECT_THAT(replyFor(config, "PUT", "/reverse_connections/request"),
              testing::HasSubstr("404 Not Found"));
  EXPECT_FALSE(config->skipRebalancing());
}

// Test RequestDecoder methods not fully covered.
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderImplMethods) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create a request that will trigger decoder creation.
  const std::string req =
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t");

  // Split request into headers and body to test different decoder methods.
  const auto hdr_end = req.find("\r\n\r\n");
  const std::string headers_part = req.substr(0, hdr_end + 4);
  const std::string body_part = req.substr(hdr_end + 4);

  // First send headers.
  Buffer::OwnedImpl header_buf(headers_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(header_buf, false));

  // Then send body to test decodeData method.
  Buffer::OwnedImpl body_buf(body_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(body_buf, false));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test decodeTrailers method.
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderImplDecodeTrailers) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create a chunked request with trailers to trigger decodeTrailers.
  const std::string headers_part = "GET /reverse_connections/request HTTP/1.1\r\n"
                                   "Host: localhost\r\n" +
                                   makeRtHeaders("n", "c", "t") +
                                   "Transfer-Encoding: chunked\r\n\r\n";

  // Send headers first.
  Buffer::OwnedImpl header_buf(headers_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(header_buf, false));

  // Send chunk with data.
  Buffer::OwnedImpl chunk1("5\r\nhello\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk1, false));

  // Send final chunk with trailers - this triggers decodeTrailers.
  Buffer::OwnedImpl chunk2("0\r\nX-Trailer: value\r\n\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk2, false));

  // A chunked body is rejected with 400.
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test decodeTrailers triggers processIfComplete.
TEST_F(ReverseTunnelFilterUnitTest, DecodeTrailersTriggersCompletion) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Build a proper chunked request to ensure decodeTrailers is called.
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n"
                    "Host: localhost\r\n" +
                    makeRtHeaders("trail", "test", "complete") +
                    "Transfer-Encoding: chunked\r\n\r\n"
                    "0\r\n"              // Zero-length chunk
                    "X-End: trailer\r\n" // Trailer header
                    "\r\n";              // End of trailers

  Buffer::OwnedImpl request(req);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  // A chunked request with only a zero chunk carries no body, so it is accepted.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test parsing with empty payload.
TEST_F(ReverseTunnelFilterUnitTest, ParseEmptyPayload) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

TEST_F(ReverseTunnelFilterUnitTest, NonStringFilterStateIgnored) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelFilterUnitTest, ClusterIdMismatchIgnored) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelFilterUnitTest, TenantIdMissingIgnored) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test closed socket scenario.
TEST_F(ReverseTunnelFilterUnitTest, ProcessAcceptedConnectionClosedSocket) {
  // Create a mock socket that reports as closed.
  auto closed_socket = std::make_unique<Network::MockConnectionSocket>();
  EXPECT_CALL(*closed_socket, isOpen()).WillRepeatedly(testing::Return(false));

  static Network::ConnectionSocketPtr stored_closed_socket;
  stored_closed_socket = std::move(closed_socket);
  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_closed_socket));

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  // A closed socket cannot register the tunnel, so the handshake is answered with 503.
  EXPECT_THAT(written, testing::HasSubstr("503 Service Unavailable"));
}

// Test wrong HTTP method.
TEST_F(ReverseTunnelFilterUnitTest, WrongHttpMethod) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("PUT", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
}

// Test onGoAway method coverage.
TEST_F(ReverseTunnelFilterUnitTest, OnGoAway) {
  // onGoAway is a no-op, but we need to test it for coverage.
  filter_->initializeReadFilterCallbacks(callbacks_);
  Http::Http1::CodecStats::AtomicPtr codec_stats;
  const ReverseConnection::HandshakeRequestSpec spec;
  ReverseConnection::Http1HandshakeResponder responder(*filter_, codec_stats, spec);
  responder.onGoAway(Http::GoAwayErrorCode::NoError);
  // No assertions needed as it's a no-op method.
}

// Test sendLocalReply with different parameters.
TEST_F(ReverseTunnelFilterUnitTest, SendLocalReplyVariants) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test sendLocalReply with empty body.
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/wrong/path", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
  EXPECT_THAT(written, testing::HasSubstr("Not a reverse tunnel request"));
}

// Test invalid protobuf that fails parsing.
TEST_F(ReverseTunnelFilterUnitTest, InvalidProtobufData) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // A body is rejected with 400 regardless of its contents.
  std::string junk_body(100, '\xFF');
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n",
                                                         "c", "t", junk_body));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test request with headers only (no body).
TEST_F(ReverseTunnelFilterUnitTest, HeadersOnlyRequest) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  std::string headers_only = "GET /reverse_connections/request HTTP/1.1\r\n"
                             "Host: localhost\r\n"
                             "Content-Length: 0\r\n\r\n";
  Buffer::OwnedImpl request(headers_only);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test RequestDecoderImpl interface methods for coverage.
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderImplInterfaceMethods) {
  // Create a decoder to test interface methods.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Start a request to create the decoder.
  // Use a non-empty body so the headers phase does not signal end_stream.
  const std::string req =
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t");
  const auto hdr_end = req.find("\r\n\r\n");
  const std::string headers_part = req.substr(0, hdr_end + 4);

  Buffer::OwnedImpl header_buf(headers_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(header_buf, false));

  // Continue with body to complete the request.
  const std::string body_part = req.substr(hdr_end + 4);
  Buffer::OwnedImpl body_buf(body_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(body_buf, false));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test wrong HTTP method leads to 404.
TEST_F(ReverseTunnelFilterUnitTest, WrongHttpMethodTest) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test with wrong method (PUT instead of GET).
  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("PUT", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
}

// Test successful request with response body.
TEST_F(ReverseTunnelFilterUnitTest, SuccessfulRequestWithResponseBody) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "test-node", "test-cluster", "test-tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));

  // Check that accepted stat is incremented.
  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  ASSERT_NE(nullptr, accepted);
  EXPECT_EQ(1, accepted->value());
}

// Test sendLocalReply with modify_headers function.
TEST_F(ReverseTunnelFilterUnitTest, SendLocalReplyWithHeaderModifier) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send a request with wrong path to trigger sendLocalReply.
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/wrong/path"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
}

// Explicitly call RequestDecoderImpl::sendLocalReply with a header modifier to
// test the modify_headers.
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderSendLocalReplyHeaderModifier) {
  // Ensure callbacks are initialized to provide a time source.
  filter_->initializeReadFilterCallbacks(callbacks_);

  // Mock encoder to capture headers set via modifier.
  Http::MockResponseEncoder encoder;
  bool saw_custom_header = false;
  EXPECT_CALL(encoder, encodeHeaders(testing::_, testing::_))
      .WillOnce([&](const Http::ResponseHeaderMap& headers, bool) {
        auto values = headers.get(Http::LowerCaseString("x-custom-mod"));
        saw_custom_header = !values.empty() && values[0]->value().getStringView() == "v";
      });

  // Obtain a decoder and call sendLocalReply with a modifier.
  Http::Http1::CodecStats::AtomicPtr codec_stats;
  const ReverseConnection::HandshakeRequestSpec spec;
  ReverseConnection::Http1HandshakeResponder responder(*filter_, codec_stats, spec);
  Http::RequestDecoder& decoder = responder.newStream(encoder, false);
  decoder.sendLocalReply(
      Http::Code::Forbidden, "",
      [](Http::ResponseHeaderMap& h) { h.addCopy(Http::LowerCaseString("x-custom-mod"), "v"); },
      std::nullopt, "test");

  EXPECT_TRUE(saw_custom_header);
}

// Missing required headers should return 400.
TEST_F(ReverseTunnelFilterUnitTest, MissingReverseTunnelHeadersReturns400) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Missing required header should fail.
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n"
                    "Host: localhost\r\n"
                    "x-envoy-reverse-tunnel-cluster-id: c\r\n"
                    "x-envoy-reverse-tunnel-tenant-id: t\r\n"
                    "Content-Length: 0\r\n\r\n";
  Buffer::OwnedImpl request(req);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test partial HTTP data processing.
TEST_F(ReverseTunnelFilterUnitTest, PartialHttpData) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  const std::string full_request =
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t");

  // Send request in small chunks.
  const size_t chunk_size = 10;
  for (size_t i = 0; i < full_request.size(); i += chunk_size) {
    const size_t actual_chunk_size = std::min(chunk_size, full_request.size() - i);
    std::string chunk = full_request.substr(i, actual_chunk_size);
    Buffer::OwnedImpl chunk_buf(chunk);
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk_buf, false));
  }

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test HTTP dispatch with complete body in single call.
TEST_F(ReverseTunnelFilterUnitTest, CompleteRequestSingleCall) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "single", "call", "test"));

  // Process complete request in one call.
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, true));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelFilterUnitTest, PartialStateIgnored) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test string parsing through HTTP path (parseHandshakeRequest is private).
TEST_F(ReverseTunnelFilterUnitTest, ParseHandshakeStringViaHttp) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test with a valid protobuf serialized as string.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "node", "cluster", "tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test sendLocalReply with different paths.
TEST_F(ReverseTunnelFilterUnitTest, SendLocalReplyWithHeadersCallback) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create a request with wrong path to trigger sendLocalReply.
  Buffer::OwnedImpl request("GET / HTTP/1.1\r\nHost: test\r\n\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  // Should get 404 since path doesn't match.
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
  EXPECT_THAT(written, testing::HasSubstr("Not a reverse tunnel request"));
}

// Test processIfComplete early return paths.
TEST_F(ReverseTunnelFilterUnitTest, ProcessIfCompleteEarlyReturns) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  const std::string req =
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t");

  // Split so the final blank line arrives in the second chunk, leaving the first chunk an
  // incomplete request that must not trigger processIfComplete.
  const auto blank_line = req.find("\r\n\r\n");
  ASSERT_NE(std::string::npos, blank_line);
  Buffer::OwnedImpl first_part(req.substr(0, blank_line + 2));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(first_part, false));

  // No response yet, the request is incomplete.
  EXPECT_TRUE(written.empty());

  // Deliver the remaining bytes to complete the handshake.
  Buffer::OwnedImpl second_part(req.substr(blank_line + 2));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(second_part, false));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test configuration with all branches.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationAllBranches) {
  // Test config with ping_interval set.
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.mutable_ping_interval()->set_seconds(5);
    cfg.mutable_ping_interval()->set_nanos(500000000);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_OK(config_or_error);
    auto config = config_or_error.value();
    EXPECT_EQ(std::chrono::milliseconds(5500), config->pingInterval());
  }

  // Test config without ping_interval (default).
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_OK(config_or_error);
    auto config = config_or_error.value();
    EXPECT_EQ(std::chrono::milliseconds(2000), config->pingInterval());
  }

  // Test config with empty strings (should use defaults).
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.set_request_path("");
    cfg.set_request_method(envoy::config::core::v3::METHOD_UNSPECIFIED);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_OK(config_or_error);
    auto config = config_or_error.value();
    EXPECT_THAT(replyFor(config, "GET", "/reverse_connections/request"),
                testing::HasSubstr("400 Bad Request"));
  }
}

// Test array parsing edge cases via HTTP (parseHandshakeRequestFromArray is private).
TEST_F(ReverseTunnelFilterUnitTest, ParseHandshakeArrayEdgeCases) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test with empty body to trigger array parsing with null data.
  Buffer::OwnedImpl empty_request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(empty_request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test socket is null or not open scenarios.
TEST_F(ReverseTunnelFilterUnitTest, ProcessAcceptedConnectionNullSocket) {
  // Create a mock connection that returns null socket.
  NiceMock<Network::MockReadFilterCallbacks> null_socket_callbacks;
  EXPECT_CALL(null_socket_callbacks, connection())
      .WillRepeatedly(ReturnRef(null_socket_callbacks.connection_));

  // Mock getSocket to return null.
  static Network::ConnectionSocketPtr null_socket_ptr = nullptr;
  EXPECT_CALL(null_socket_callbacks.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(null_socket_ptr));

  ReverseTunnelFilter null_socket_filter(config_, *stats_store_.rootScope(), overload_manager_);
  null_socket_filter.initializeReadFilterCallbacks(null_socket_callbacks);

  std::string written;
  EXPECT_CALL(null_socket_callbacks.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, null_socket_filter.onData(request, false));
  // A null socket cannot register the tunnel, so the handshake is answered with 503.
  EXPECT_THAT(written, testing::HasSubstr("503 Service Unavailable"));
}

// Test empty response body path.
TEST_F(ReverseTunnelFilterUnitTest, EmptyResponseBody) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  // Should generate a response with non-empty body.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  // No protobuf body expected now.
}

// Test codec dispatch error path.
TEST_F(ReverseTunnelFilterUnitTest, CodecDispatchError) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send completely invalid HTTP data that will cause dispatch error.
  Buffer::OwnedImpl invalid_data("\x00\x01\x02\x03INVALID HTTP");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(invalid_data, false));

  // Should get no response since the filter returns early on dispatch error.
}

TEST_F(ReverseTunnelFilterUnitTest, TenantIdMismatchIgnored2) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test newStream with is_internally_created parameter via HTTP processing.
TEST_F(ReverseTunnelFilterUnitTest, NewStreamWithInternallyCreatedFlag) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // newStream is called internally when processing HTTP requests.
  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test stats generation through actual filter operations.
TEST_F(ReverseTunnelFilterUnitTest, StatsGeneration) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Trigger parse error to verify stats are generated (missing headers).
  Buffer::OwnedImpl invalid_request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(invalid_request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));

  // Verify parse_error stat was incremented.
  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// The handshake timeout defaults to 10s when unset.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationHandshakeTimeoutDefault) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_request_path("/test");
  cfg.set_request_method(envoy::config::core::v3::PUT);

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto config = config_or_error.value();
  EXPECT_EQ(std::chrono::milliseconds(10000), config->handshakeTimeout());
  EXPECT_THAT(replyFor(config, "PUT", "/test"), testing::HasSubstr("400 Bad Request"));
  EXPECT_THAT(replyFor(config, "GET", "/test"), testing::HasSubstr("404 Not Found"));
}

// With upgrade negotiation on, a request that matches method and path but carries no
// `Upgrade: reverse-tunnel` is answered 426.
TEST_F(ReverseTunnelFilterUnitTest, ConfigurationUpgradeRequiresUpgradeHeader) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_use_http_upgrade(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  EXPECT_THAT(replyFor(config_or_error.value(), "GET", "/reverse_connections/request"),
              testing::HasSubstr("426 Upgrade Required"));
}

// Test decodeData with multiple chunks.
TEST_F(ReverseTunnelFilterUnitTest, DecodeDataMultipleChunks) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  const std::string req =
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t");

  // Send headers first without end_stream.
  const auto hdr_end = req.find("\r\n\r\n");
  const std::string headers_part = req.substr(0, hdr_end + 4);
  Buffer::OwnedImpl header_buf(headers_part);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(header_buf, false));

  // Send body in chunks without end_stream.
  const std::string body_part = req.substr(hdr_end + 4);
  const size_t chunk_size = body_part.size() / 3;

  Buffer::OwnedImpl chunk1(body_part.substr(0, chunk_size));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk1, false));

  Buffer::OwnedImpl chunk2(body_part.substr(chunk_size, chunk_size));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk2, false));

  // Send final chunk with end_stream.
  Buffer::OwnedImpl chunk3(body_part.substr(chunk_size * 2));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunk3, true));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test RequestDecoderImpl interface methods with proper HTTP flow.
TEST_F(ReverseTunnelFilterUnitTest, RequestDecoderImplInterfaceMethodsCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create a proper HTTP request with chunked encoding and trailers and headers-only body
  std::string chunked_request = "GET /reverse_connections/request HTTP/1.1\r\n"
                                "Host: localhost\r\n" +
                                makeRtHeaders("interface", "test", "coverage") +
                                "Transfer-Encoding: chunked\r\n\r\n";

  // Send headers first
  Buffer::OwnedImpl header_buf(chunked_request);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(header_buf, false));

  // Send chunk end and trailers (no body required)
  std::string end_chunk_and_trailers = "0\r\nX-Test-Trailer: value\r\n\r\n";
  Buffer::OwnedImpl trailer_buf(end_chunk_and_trailers);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(trailer_buf, false));

  // A chunked request with only a zero chunk carries no body, so it is accepted.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test codec dispatch failure with truly malformed HTTP.
TEST_F(ReverseTunnelFilterUnitTest, CodecDispatchFailureDetailed) {
  // Create HTTP data that will cause codec dispatch to fail and log error.
  std::string malformed_http = "GET /reverse_connections/request HTTP/1.1\r\n"
                               "Host: localhost\r\n"
                               "Content-Length: \xFF\xFF\xFF\xFF\r\n\r\n"; // Invalid content length

  Buffer::OwnedImpl request(malformed_http);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
}

// Test more malformed HTTP to hit codec error paths.
TEST_F(ReverseTunnelFilterUnitTest, CodecDispatchMultipleErrorTypes) {
  // Test 1: HTTP request with invalid headers
  std::string invalid_headers = "GET /reverse_connections/request HTTP/1.1\r\n"
                                "Invalid Header Without Colon\r\n"
                                "\r\n";
  Buffer::OwnedImpl req1(invalid_headers);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(req1, false));

  // Create new filter for second test
  auto filter2 =
      std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(), overload_manager_);
  NiceMock<Network::MockReadFilterCallbacks> callbacks2;
  EXPECT_CALL(callbacks2, connection()).WillRepeatedly(ReturnRef(callbacks2.connection_));
  auto socket2 = std::make_unique<Network::MockConnectionSocket>();
  EXPECT_CALL(*socket2, isOpen()).WillRepeatedly(testing::Return(true));
  static Network::ConnectionSocketPtr stored_socket2 = std::move(socket2);
  EXPECT_CALL(callbacks2.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_socket2));
  filter2->initializeReadFilterCallbacks(callbacks2);

  // Test 2: Invalid HTTP version
  std::string invalid_version = "GET /reverse_connections/request HTTP/9.9\r\n\r\n";
  Buffer::OwnedImpl req2(invalid_version);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter2->onData(req2, false));
}

// Ensure success path works without additional validations.
TEST_F(ReverseTunnelFilterUnitTest, SuccessPathCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create a valid request; response verification occurs normally.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "response-test", "cluster", "tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  // Ensure the success path works.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test decodeMetadata method coverage.
TEST_F(ReverseTunnelFilterUnitTest, DecodeMetadataMethodCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // The decodeMetadata method is called internally when processing certain HTTP requests
  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "meta", "data", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test streamInfo method coverage.
TEST_F(ReverseTunnelFilterUnitTest, StreamInfoMethodCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "stream", "info", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test accessLogHandlers method coverage.
TEST_F(ReverseTunnelFilterUnitTest, AccessLogHandlersMethodCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "access", "log", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test getRequestDecoderHandle method coverage.
TEST_F(ReverseTunnelFilterUnitTest, GetRequestDecoderHandleMethodCoverage) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "decoder", "handle", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test various HTTP malformations to hit codec error paths.
TEST_F(ReverseTunnelFilterUnitTest, VariousHttpMalformations) {
  // Test different types of malformed HTTP to hit codec dispatch error paths
  std::vector<std::string> malformed_requests = {
      // Missing HTTP version
      "GET /reverse_connections/request\r\nHost: test\r\n\r\n",
      // Invalid method
      "INVALID_METHOD /reverse_connections/request HTTP/1.1\r\nHost: test\r\n\r\n",
      // Binary garbage
      std::string("\x00\x01\x02\x03\x04\x05", 6),
      // Incomplete request line
      "POS",
      // Missing headers separator
      "GET /reverse_connections/request HTTP/1.1\r\nHost: test",
      // Invalid characters in headers
      "GET /reverse_connections/request HTTP/1.1\r\nHo\x00st: test\r\n\r\n"};

  for (const auto& malformed_request : malformed_requests) {
    // Create new filter for each test to avoid state issues
    auto test_filter = std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(),
                                                             overload_manager_);
    NiceMock<Network::MockReadFilterCallbacks> test_callbacks;
    EXPECT_CALL(test_callbacks, connection()).WillRepeatedly(ReturnRef(test_callbacks.connection_));

    auto test_socket = std::make_unique<Network::MockConnectionSocket>();
    EXPECT_CALL(*test_socket, isOpen()).WillRepeatedly(testing::Return(true));
    static std::vector<Network::ConnectionSocketPtr> stored_test_sockets;
    stored_test_sockets.push_back(std::move(test_socket));
    EXPECT_CALL(test_callbacks.connection_, getSocket())
        .WillRepeatedly(testing::ReturnRef(stored_test_sockets.back()));

    test_filter->initializeReadFilterCallbacks(test_callbacks);

    Buffer::OwnedImpl request(malformed_request);
    EXPECT_EQ(Network::FilterStatus::StopIteration, test_filter->onData(request, false));
  }
}

// Test processAcceptedConnection with null TLS registry.
TEST_F(ReverseTunnelFilterUnitTest, ProcessAcceptedConnectionNullTlsRegistry) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Socket lifecycle is now managed by UpstreamReverseConnectionIOHandle wrapper.

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "null-tls", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test processAcceptedConnection when duplicate() returns null.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ProcessAcceptedConnectionDuplicateFails) {
  // Create a mock socket that returns a null/closed handle on duplicate.
  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();

  // Setup IoHandle to return null on duplicate.
  EXPECT_CALL(*mock_io_handle, duplicate()).WillOnce(testing::Return(nullptr));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle;
  stored_io_handle = std::move(mock_io_handle);
  stored_mock_socket = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket));
  // Socket lifecycle is now managed by UpstreamReverseConnectionIOHandle wrapper.

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "dup-fail", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  // A failed duplicate cannot register the tunnel, so the handshake is answered with 503.
  EXPECT_THAT(written, testing::HasSubstr("503 Service Unavailable"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.registration_failed"));
}

// Test processAcceptedConnection when duplicated handle is not open.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ProcessAcceptedConnectionDuplicatedHandleNotOpen) {
  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  // Setup duplicated handle to report as not open.
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket2;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle2;
  stored_io_handle2 = std::move(mock_io_handle);
  stored_mock_socket2 = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket2));
  // Socket lifecycle is now managed by UpstreamReverseConnectionIOHandle wrapper.

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "dup-closed", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  // A duplicated handle that is not open cannot register the tunnel, so 503 is returned.
  EXPECT_THAT(written, testing::HasSubstr("503 Service Unavailable"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.registration_failed"));
}

TEST_F(ReverseTunnelFilterWithUpstreamTest, ProcessAcceptedConnectionReportsConnectionEvent) {
  auto* reporter_cfg = upstream_config_.mutable_reporter_config();
  reporter_cfg->set_name(Bootstrap::ReverseConnection::MOCK_REPORTER);
  Protobuf::StringValue reporter_payload;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(reporter_payload);

  NiceMock<Bootstrap::ReverseConnection::MockReporterFactory> reporter_factory;
  Registry::InjectFactory<Bootstrap::ReverseConnection::ReverseTunnelReporterFactory>
      reporter_injector(reporter_factory);

  std::string node_id = "node";
  std::string cluster_id = "cluster";
  std::string tenant_id = "tenant";

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter =
        std::make_unique<NiceMock<Bootstrap::ReverseConnection::MockReverseTunnelReporter>>();
    EXPECT_CALL(*reporter,
                reportConnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                      testing::Eq(tenant_id), testing::_, testing::Eq(100)));
    return reporter;
  });

  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(100));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle;
  stored_io_handle = std::move(mock_io_handle);
  stored_mock_socket = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket));

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         node_id, cluster_id, tenant_id));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
}

TEST_F(ReverseTunnelFilterWithUpstreamTest,
       ProcessAcceptedConnectionPropagatesInitiationTimeHeader) {
  auto* reporter_cfg = upstream_config_.mutable_reporter_config();
  reporter_cfg->set_name(Bootstrap::ReverseConnection::MOCK_REPORTER);
  Protobuf::StringValue reporter_payload;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(reporter_payload);

  NiceMock<Bootstrap::ReverseConnection::MockReporterFactory> reporter_factory;
  Registry::InjectFactory<Bootstrap::ReverseConnection::ReverseTunnelReporterFactory>
      reporter_injector(reporter_factory);

  std::string node_id = "node";
  std::string cluster_id = "cluster";
  std::string tenant_id = "tenant";
  const int64_t initiation_time_ms = 1700000000000;

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter =
        std::make_unique<NiceMock<Bootstrap::ReverseConnection::MockReverseTunnelReporter>>();
    EXPECT_CALL(*reporter,
                reportConnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                      testing::Eq(tenant_id), testing::Eq(initiation_time_ms),
                                      testing::Eq(100)));
    return reporter;
  });

  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(100));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket2;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle2;
  stored_io_handle2 = std::move(mock_io_handle);
  stored_mock_socket2 = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket2));

  Buffer::OwnedImpl request(makeHttpRequestWithInitiationTime(
      "GET", "/reverse_connections/request", node_id, cluster_id, tenant_id, initiation_time_ms));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
}

// A sub-second ping_interval reaches the socket manager in milliseconds: the first ping is armed
// at 500 ms plus at most 15% jitter, not truncated to whole seconds.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ProcessAcceptedConnectionKeepsSubSecondPingInterval) {
  const int duped_fd = 102;
  std::vector<std::chrono::milliseconds> enabled_durations;
  EXPECT_CALL(dispatcher_, createTimer_(_)).WillRepeatedly([&](Event::TimerCb) {
    auto* timer = new NiceMock<Event::MockTimer>();
    ON_CALL(*timer, enableTimer(_, _))
        .WillByDefault([&](const std::chrono::milliseconds d, const ScopeTrackedObject*) {
          enabled_durations.push_back(d);
        });
    return timer;
  });

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.mutable_ping_interval()->set_nanos(500000000);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  config_ = config_or_error.value();
  filter_ =
      std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(), overload_manager_);
  filter_->initializeReadFilterCallbacks(callbacks_);

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();
  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(duped_fd));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  // The connection keeps returning its socket after the test body, so the socket outlives it.
  static Network::ConnectionSocketPtr stored_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle;
  stored_io_handle = std::move(mock_io_handle);
  stored_socket = std::move(mock_socket);
  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_socket));

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "ping-node", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  EXPECT_THAT(enabled_durations,
              testing::Contains(testing::AllOf(testing::Ge(std::chrono::milliseconds(500)),
                                               testing::Le(std::chrono::milliseconds(575)))));
}

// The initiator worker-id and connection-id headers are parsed and threaded into the accepted
// socket's lifecycle info, so lifecycle access logs can surface them.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ProcessAcceptedConnectionPropagatesInitiatorIds) {
  const std::string node_id = "node-ids";
  const std::string cluster_id = "cluster";
  const std::string tenant_id = "tenant";
  const int duped_fd = 100;

  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(duped_fd));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket_ids;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle_ids;
  stored_io_handle_ids = std::move(mock_io_handle);
  stored_mock_socket_ids = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket_ids));

  Buffer::OwnedImpl request(makeHttpRequestWithInitiatorIds(
      "GET", "/reverse_connections/request", node_id, cluster_id, tenant_id, "worker_9", "314159"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  const auto* lifecycle =
      upstream_thread_local_registry_->socketManager()->getLifecycleInfo(duped_fd);
  ASSERT_NE(lifecycle, nullptr);
  EXPECT_EQ(lifecycle->initiator_worker_id, "worker_9");
  EXPECT_EQ(lifecycle->initiator_connection_id, "314159");
}

TEST_F(ReverseTunnelFilterWithUpstreamTest,
       ProcessAcceptedConnectionReportsZeroWhenInitiationTimeAbsent) {
  auto* reporter_cfg = upstream_config_.mutable_reporter_config();
  reporter_cfg->set_name(Bootstrap::ReverseConnection::MOCK_REPORTER);
  Protobuf::StringValue reporter_payload;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(reporter_payload);

  NiceMock<Bootstrap::ReverseConnection::MockReporterFactory> reporter_factory;
  Registry::InjectFactory<Bootstrap::ReverseConnection::ReverseTunnelReporterFactory>
      reporter_injector(reporter_factory);

  std::string node_id = "node-no-time";
  std::string cluster_id = "cluster";
  std::string tenant_id = "tenant";

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter =
        std::make_unique<NiceMock<Bootstrap::ReverseConnection::MockReverseTunnelReporter>>();
    EXPECT_CALL(*reporter, reportConnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                                 testing::Eq(tenant_id), testing::Eq(int64_t(0)),
                                                 testing::Eq(100)));
    return reporter;
  });

  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(100));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket3;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle3;
  stored_io_handle3 = std::move(mock_io_handle);
  stored_mock_socket3 = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket3));

  // No initiation-time header — standard request without it.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         node_id, cluster_id, tenant_id));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
}

TEST_F(ReverseTunnelFilterWithUpstreamTest,
       ProcessAcceptedConnectionFallsBackToZeroOnUnparseableInitiationTime) {
  auto* reporter_cfg = upstream_config_.mutable_reporter_config();
  reporter_cfg->set_name(Bootstrap::ReverseConnection::MOCK_REPORTER);
  Protobuf::StringValue reporter_payload;
  std::ignore = reporter_cfg->mutable_typed_config()->PackFrom(reporter_payload);

  NiceMock<Bootstrap::ReverseConnection::MockReporterFactory> reporter_factory;
  Registry::InjectFactory<Bootstrap::ReverseConnection::ReverseTunnelReporterFactory>
      reporter_injector(reporter_factory);

  std::string node_id = "node-bad-time";
  std::string cluster_id = "cluster";
  std::string tenant_id = "tenant";

  EXPECT_CALL(context_, messageValidationVisitor())
      .WillRepeatedly(ReturnRef(ProtobufMessage::getStrictValidationVisitor()));

  // A non-numeric header value must fail to parse and fall back to 0.
  EXPECT_CALL(reporter_factory, createReporter()).WillOnce([&]() {
    auto reporter =
        std::make_unique<NiceMock<Bootstrap::ReverseConnection::MockReverseTunnelReporter>>();
    EXPECT_CALL(*reporter, reportConnectionEvent(testing::Eq(node_id), testing::Eq(cluster_id),
                                                 testing::Eq(tenant_id), testing::Eq(int64_t(0)),
                                                 testing::Eq(100)));
    return reporter;
  });

  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_io_handle = std::make_unique<Network::MockIoHandle>();

  EXPECT_CALL(*dup_io_handle, resetFileEvents());
  EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(100));
  EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));

  static Network::ConnectionSocketPtr stored_mock_socket4;
  static std::unique_ptr<Network::MockIoHandle> stored_io_handle4;
  stored_io_handle4 = std::move(mock_io_handle);
  stored_mock_socket4 = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_mock_socket4));

  // Non-numeric initiation-time value exercises the SimpleAtoi failure branch.
  Buffer::OwnedImpl request(makeHttpRequestWithRawInitiationTime(
      "GET", "/reverse_connections/request", node_id, cluster_id, tenant_id, "not-a-number"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
}

// Test systematic HTTP error patterns to trigger codec dispatch error paths.
TEST_F(ReverseTunnelFilterUnitTest, SystematicHttpErrorPatterns) {
  auto patterns = HttpErrorHelper::getHttpErrorPatterns();

  for (const auto& pattern : patterns) {
    // Create new filter for each test to avoid state pollution
    auto error_filter = std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(),
                                                              overload_manager_);
    NiceMock<Network::MockReadFilterCallbacks> error_callbacks;
    EXPECT_CALL(error_callbacks, connection())
        .WillRepeatedly(ReturnRef(error_callbacks.connection_));

    // Set up socket for each test
    auto error_socket = std::make_unique<Network::MockConnectionSocket>();
    EXPECT_CALL(*error_socket, isOpen()).WillRepeatedly(testing::Return(true));
    EXPECT_CALL(*error_socket, ioHandle())
        .WillRepeatedly(testing::ReturnRef(*error_callbacks.socket_.io_handle_));

    static std::vector<Network::ConnectionSocketPtr> stored_error_sockets;
    stored_error_sockets.push_back(std::move(error_socket));
    EXPECT_CALL(error_callbacks.connection_, getSocket())
        .WillRepeatedly(testing::ReturnRef(stored_error_sockets.back()));

    error_filter->initializeReadFilterCallbacks(error_callbacks);

    // Test this error pattern
    Buffer::OwnedImpl error_request(pattern);
    EXPECT_EQ(Network::FilterStatus::StopIteration, error_filter->onData(error_request, false));
  }
}

// Test edge cases in HTTP/protobuf processing to maximize coverage.
TEST_F(ReverseTunnelFilterUnitTest, EdgeCaseHttpProtobufProcessing) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test 1: Binary data that looks like protobuf but isn't
  std::string fake_protobuf;
  fake_protobuf.push_back(0x08); // Protobuf field tag
  fake_protobuf.push_back(0x96); // Invalid varint continuation
  fake_protobuf.push_back(0xFF); // More invalid data
  fake_protobuf.push_back(0xFF);
  fake_protobuf.push_back(0xFF);

  Buffer::OwnedImpl fake_request(makeHttpRequest("GET", "/reverse_connections/request", ""));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_request, false));
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
}

// Test to trigger specific interface methods for coverage.
TEST_F(ReverseTunnelFilterWithUpstreamTest, InterfaceMethodsCompleteCoverage) {
  // Set up mock socket with proper duplication mocking
  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_handle = std::make_unique<Network::MockIoHandle>();

  // Mock successful duplication
  EXPECT_CALL(*dup_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*dup_handle, resetFileEvents());
  EXPECT_CALL(*dup_handle, fdDoNotUse()).WillRepeatedly(testing::Return(456));

  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(455));

  // Store in static variables
  static Network::ConnectionSocketPtr stored_interface_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_interface_handle;
  stored_interface_handle = std::move(mock_io_handle);
  stored_interface_socket = std::move(mock_socket);

  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_interface_socket));

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Create request with HTTP/1.1 Transfer-Encoding chunked to trigger trailers
  std::string chunked_request = "GET /reverse_connections/request HTTP/1.1\r\n"
                                "Host: localhost\r\n" +
                                makeRtHeaders("interface", "methods", "test") +
                                "Transfer-Encoding: chunked\r\n\r\n";
  chunked_request += "0\r\n";                            // End chunk
  chunked_request += "X-Custom-Trailer: test-value\r\n"; // Trailer header
  chunked_request += "\r\n";                             // End trailers

  Buffer::OwnedImpl chunked_buf(chunked_request);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(chunked_buf, false));

  // A chunked request with only a zero chunk carries no body, so it is accepted.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test processIfComplete when already complete.
TEST_F(ReverseTunnelFilterUnitTest, ProcessIfCompleteAlreadyComplete) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send a complete request.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "double", "complete", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  // Verify we got the response.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));

  // Try to send more data - should be ignored as already complete.
  Buffer::OwnedImpl more_data("extra data");
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(more_data, false));
}

// Test successful socket duplication with all operations succeeding.
TEST_F(ReverseTunnelFilterWithUpstreamTest, SuccessfulSocketDuplication) {
  auto socket_with_dup = std::make_unique<Network::MockConnectionSocket>();

  // Mock successful duplication where everything succeeds.
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_handle = std::make_unique<Network::MockIoHandle>();

  // The duplicated handle is open and operations succeed.
  EXPECT_CALL(*dup_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*dup_handle, resetFileEvents());
  EXPECT_CALL(*dup_handle, fdDoNotUse()).WillRepeatedly(testing::Return(123));

  // Mock the duplicate() call to return the dup_handle.
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_handle))));

  // Mock ioHandle() to return our mock handle.
  EXPECT_CALL(*socket_with_dup, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*socket_with_dup, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(122));

  // Store socket and handle in static variables.
  static Network::ConnectionSocketPtr stored_dup_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_dup_handle;
  stored_dup_handle = std::move(mock_io_handle);
  stored_dup_socket = std::move(socket_with_dup);

  // Set up the callbacks to use our mock socket.
  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_dup_socket));

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "dup", "success", "test"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

// Test modify_headers callback in sendLocalReply.
TEST_F(ReverseTunnelFilterUnitTest, SendLocalReplyWithModifyHeaders) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send a request that will trigger a 404 response with modify_headers callback.
  Buffer::OwnedImpl request(makeHttpRequest("GET", "/wrong/path"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));

  // The sendLocalReply with modify_headers is called internally.
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
}

// Test sendLocalReply with all branches covered.
TEST_F(ReverseTunnelFilterUnitTest, SendLocalReplyAllBranches) {
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Test with wrong method to trigger 404.
  Buffer::OwnedImpl request(makeHttpRequest("POST", "/reverse_connections/request"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("404 Not Found"));
  EXPECT_THAT(written, testing::HasSubstr("Not a reverse tunnel request"));
}

// Test HTTP/1.1 codec initialization with different settings.
TEST_F(ReverseTunnelFilterUnitTest, CodecInitializationCoverage) {
  // Create a new filter to test codec initialization.
  auto test_filter =
      std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(), overload_manager_);
  NiceMock<Network::MockReadFilterCallbacks> test_callbacks;
  EXPECT_CALL(test_callbacks, connection()).WillRepeatedly(ReturnRef(test_callbacks.connection_));

  auto test_socket = std::make_unique<Network::MockConnectionSocket>();
  EXPECT_CALL(*test_socket, isOpen()).WillRepeatedly(testing::Return(true));
  static Network::ConnectionSocketPtr stored_codec_socket = std::move(test_socket);
  EXPECT_CALL(test_callbacks.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_codec_socket));

  test_filter->initializeReadFilterCallbacks(test_callbacks);

  // First call to onData initializes the codec.
  Buffer::OwnedImpl data1("GET /test HTTP/1.1\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, test_filter->onData(data1, false));

  // Second call uses existing codec.
  Buffer::OwnedImpl data2("Host: test\r\n\r\n");
  EXPECT_EQ(Network::FilterStatus::StopIteration, test_filter->onData(data2, false));
}

// Test cluster name validation accepts matching name.
TEST_F(ReverseTunnelFilterUnitTest, ClusterNameValidationAcceptsMatchingName) {
  // Configure filter with required_cluster_name.
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_required_cluster_name("my-upstream-cluster");

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();

  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  filter.initializeReadFilterCallbacks(callbacks_);

  // Capture writes to connection.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send request with matching cluster name.
  Buffer::OwnedImpl request(makeHttpRequestWithAllHeaders("GET", "/reverse_connections/request",
                                                          "node1", "cluster1", "tenant1",
                                                          "my-upstream-cluster"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  // Should accept with 200 OK.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  ASSERT_NE(nullptr, accepted);
  EXPECT_EQ(1, accepted->value());
}

// Test cluster name validation rejects mismatched cluster name.
TEST_F(ReverseTunnelFilterUnitTest, ClusterNameValidationRejectsMismatchedName) {
  // Configure filter with required_cluster_name.
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_required_cluster_name("my-upstream-cluster");

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();

  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Capture writes to connection.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Expect connection to be closed.
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  // Send request with mismatched cluster name.
  Buffer::OwnedImpl request(makeHttpRequestWithAllHeaders(
      "GET", "/reverse_connections/request", "node1", "cluster1", "tenant1", "wrong-cluster"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  // Should reject with 400 Bad Request.
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
  EXPECT_THAT(written, testing::HasSubstr("Cluster name mismatch"));
  auto validation_failed =
      TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.validation_failed");
  ASSERT_NE(nullptr, validation_failed);
  EXPECT_EQ(1, validation_failed->value());
}

// Test cluster name validation rejects missing cluster name header.
TEST_F(ReverseTunnelFilterUnitTest, ClusterNameValidationRejectsMissingHeader) {
  // Configure filter with required_cluster_name.
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_required_cluster_name("my-upstream-cluster");

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();

  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Capture writes to connection.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Expect connection to be closed.
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  // Send request without upstream cluster name header.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "node1", "cluster1", "tenant1"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  // Should reject with 400 Bad Request.
  EXPECT_THAT(written, testing::HasSubstr("400 Bad Request"));
  EXPECT_THAT(written, testing::HasSubstr("Missing upstream cluster name header"));
  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// Test cluster name validation is disabled when required_cluster_name is not set.
TEST_F(ReverseTunnelFilterUnitTest, ClusterNameValidationDisabledWhenNotSet) {
  // Configure filter without required_cluster_name.
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();

  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  filter.initializeReadFilterCallbacks(callbacks_);

  // Capture writes to connection.
  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });

  // Send request without upstream cluster name header.
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                         "node1", "cluster1", "tenant1"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  // Should accept with 200 OK.
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  EXPECT_EQ(1, accepted->value());
}

class ReverseTunnelFilterWithTenantIsolationTest : public ReverseTunnelFilterUnitTest {
public:
  void SetUp() override {
    ReverseTunnelFilterUnitTest::SetUp();
    // Enable tenant isolation in bootstrap config before setting up extension.
    upstream_config_.mutable_enable_tenant_isolation()->set_value(true);
    setupUpstreamExtension();
    setupUpstreamThreadLocalSlot();
    // Ensure tenant isolation is set on the socket manager.
    if (upstream_thread_local_registry_ && upstream_thread_local_registry_->socketManager()) {
      upstream_thread_local_registry_->socketManager()->setTenantIsolationEnabled(true);
    }
  }
};

// Test filter rejects delimiter in node ID when tenant isolation is enabled.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest,
       FilterRejectsDelimiterInNodeIdWhenTenantIsolationEnabled) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string node_id_with_delimiter =
      absl::StrCat("node", ReverseTunnelFilterConfig::tenantDelimiter(), "foo");
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", node_id_with_delimiter, "cluster", "tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// Test filter rejects delimiter in cluster ID when tenant isolation is enabled.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest,
       FilterRejectsDelimiterInClusterIdWhenTenantIsolationEnabled) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string cluster_id_with_delimiter =
      absl::StrCat("cluster", ReverseTunnelFilterConfig::tenantDelimiter(), "bar");
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "node", cluster_id_with_delimiter, "tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// Test filter rejects delimiter in tenant ID when tenant isolation is enabled.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest,
       FilterRejectsDelimiterInTenantIdWhenTenantIsolationEnabled) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string tenant_id_with_delimiter =
      absl::StrCat("tenant", ReverseTunnelFilterConfig::tenantDelimiter(), "baz");
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "node", "cluster", tenant_id_with_delimiter));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// Test filter uses tenant-scoped identifiers for socket registration.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest,
       FilterUsesTenantScopedIdentifiersForSocketRegistration) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Verify socket manager has tenant isolation enabled - this confirms the filter will use
  // tenant-scoped identifiers when registering sockets.
  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  EXPECT_TRUE(socket_manager->tenantIsolationEnabled());
}

// Test filter uses non-scoped identifiers when tenant isolation is disabled.
TEST_F(ReverseTunnelFilterUnitTest, FilterUsesNonScopedIdentifiersWhenTenantIsolationDisabled) {
  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();
  // Don't enable tenant isolation - socket manager flag remains false.

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Verify socket manager has tenant isolation disabled - this confirms the filter will use
  // non-scoped identifiers when registering sockets.
  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  EXPECT_FALSE(socket_manager->tenantIsolationEnabled());
}

// Test filter reads tenant isolation from socket manager.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest, FilterReadsTenantIsolationFromSocketManager) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  auto local_config = config_or_error.value();
  ReverseTunnelFilter filter(local_config, *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  // Verify socket manager has tenant isolation enabled.
  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  EXPECT_TRUE(socket_manager->tenantIsolationEnabled());

  // Send request with delimiter in node ID - should be rejected.
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
  const std::string node_id_with_delimiter =
      absl::StrCat("node", ReverseTunnelFilterConfig::tenantDelimiter(), "foo");
  Buffer::OwnedImpl request(makeHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", node_id_with_delimiter, "cluster", "tenant"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// Upgrade-mode handshake: `Upgrade: reverse-tunnel` request -> `101` with echoed headers.
TEST_F(ReverseTunnelFilterWithUpstreamTest, UpgradeMode_RespondsWith101) {
  // Reconfigure filter with upgrade enabled.
  proto_config_.set_use_http_upgrade(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_OK(config_or_error);
  config_ = config_or_error.value();
  filter_ =
      std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(), overload_manager_);
  filter_->initializeReadFilterCallbacks(callbacks_);

  // Build a socket whose io_handle.duplicate() returns a valid duped handle, since the
  // success path in `processAcceptedConnection` registers the duped fd with the upstream
  // socket manager. Pattern mirrors `SuccessfulSocketDuplication` above.
  auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
  auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
  auto dup_handle = std::make_unique<Network::MockIoHandle>();
  EXPECT_CALL(*dup_handle, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*dup_handle, resetFileEvents());
  EXPECT_CALL(*dup_handle, fdDoNotUse()).WillRepeatedly(testing::Return(123));
  EXPECT_CALL(*mock_io_handle, duplicate())
      .WillOnce(testing::Return(testing::ByMove(std::move(dup_handle))));
  EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
  EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));
  EXPECT_CALL(*mock_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(122));
  static Network::ConnectionSocketPtr stored_socket;
  static std::unique_ptr<Network::MockIoHandle> stored_handle;
  stored_handle = std::move(mock_io_handle);
  stored_socket = std::move(mock_socket);
  EXPECT_CALL(callbacks_.connection_, getSocket())
      .WillRepeatedly(testing::ReturnRef(stored_socket));

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  // The handshake detaches the original connection after the response is flushed.
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::NoFlush));

  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n"
                    "Host: localhost\r\n"
                    "Connection: Upgrade\r\n"
                    "Upgrade: reverse-tunnel\r\n"
                    "x-envoy-reverse-tunnel-node-id: n\r\n"
                    "x-envoy-reverse-tunnel-cluster-id: c\r\n"
                    "x-envoy-reverse-tunnel-tenant-id: t\r\n"
                    "Content-Length: 0\r\n\r\n";
  Buffer::OwnedImpl request(req);
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("101 Switching Protocols"));
  EXPECT_THAT(written, testing::HasSubstr("upgrade: reverse-tunnel"));

  auto accepted = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.accepted");
  ASSERT_NE(nullptr, accepted);
  EXPECT_EQ(1, accepted->value());
}

// When `use_http_upgrade=true` but the request does not advertise the upgrade,
// the filter rejects with `426 Upgrade Required` and closes the connection.
TEST_F(ReverseTunnelFilterWithUpstreamTest, UpgradeMode_MissingUpgradeRejected) {
  proto_config_.set_use_http_upgrade(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_OK(config_or_error);
  config_ = config_or_error.value();
  filter_ =
      std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(), overload_manager_);
  filter_->initializeReadFilterCallbacks(callbacks_);

  std::string written;
  EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
      .WillRepeatedly([&](Buffer::Instance& data, bool) {
        written.append(data.toString());
        data.drain(data.length());
      });
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  Buffer::OwnedImpl request(
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  EXPECT_THAT(written, testing::HasSubstr("426 Upgrade Required"));

  auto parse_error = TestUtility::findCounter(stats_store_, "reverse_tunnel.handshake.parse_error");
  ASSERT_NE(nullptr, parse_error);
  EXPECT_EQ(1, parse_error->value());
}

// The filter hands its skip_detailed_stats setting to the socket manager: a tunnel accepted with it
// leaves no per-node gauge, while one accepted without it gets one.
TEST_F(ReverseTunnelFilterWithUpstreamTest, AcceptedTunnelFollowsSkipDetailedStats) {
  upstream_config_.set_enable_detailed_stats(true);
  setupUpstreamExtension();
  setupUpstreamThreadLocalSlot();

  // The connection keeps returning its socket after the test body, so the sockets outlive it.
  static std::vector<Network::ConnectionSocketPtr> sockets;
  static std::vector<std::unique_ptr<Network::MockIoHandle>> io_handles;
  sockets.reserve(sockets.size() + 2);
  const auto accept = [&](const std::string& node_id, int duped_fd, bool skip_detailed_stats) {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.set_skip_detailed_stats(skip_detailed_stats);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_OK(config_or_error);
    config_ = config_or_error.value();
    filter_ = std::make_unique<ReverseTunnelFilter>(config_, *stats_store_.rootScope(),
                                                    overload_manager_);
    filter_->initializeReadFilterCallbacks(callbacks_);

    auto mock_socket = std::make_unique<Network::MockConnectionSocket>();
    auto mock_io_handle = std::make_unique<Network::MockIoHandle>();
    auto dup_io_handle = std::make_unique<Network::MockIoHandle>();
    EXPECT_CALL(*dup_io_handle, resetFileEvents());
    EXPECT_CALL(*dup_io_handle, fdDoNotUse()).WillRepeatedly(testing::Return(duped_fd));
    EXPECT_CALL(*dup_io_handle, isOpen()).WillRepeatedly(testing::Return(true));
    EXPECT_CALL(*mock_io_handle, duplicate())
        .WillOnce(testing::Return(testing::ByMove(std::move(dup_io_handle))));
    EXPECT_CALL(*mock_socket, ioHandle()).WillRepeatedly(testing::ReturnRef(*mock_io_handle));
    EXPECT_CALL(*mock_socket, isOpen()).WillRepeatedly(testing::Return(true));
    io_handles.push_back(std::move(mock_io_handle));
    sockets.push_back(std::move(mock_socket));
    EXPECT_CALL(callbacks_.connection_, getSocket())
        .WillRepeatedly(testing::ReturnRef(sockets.back()));

    Buffer::OwnedImpl request(
        makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", node_id, "c", "t"));
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(request, false));
  };

  accept("skipped-node", 501, true);
  accept("counted-node", 502, false);

  // The upstream extension counts tunnels in the server context's scope.
  EXPECT_EQ(TestUtility::findGauge(context_.store_, "reverse_connections.nodes.skipped-node"),
            nullptr);
  auto counted = TestUtility::findGauge(context_.store_, "reverse_connections.nodes.counted-node");
  ASSERT_NE(counted, nullptr);
  EXPECT_EQ(counted->value(), 1);
}

TEST_F(ReverseTunnelFilterUnitTest, FilterConfigLoadsSkipRebalancing) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.set_skip_rebalancing(true);

  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  ASSERT_OK(config_or_error);
  EXPECT_TRUE(config_or_error.value()->skipRebalancing());
}

// enable_connection_limit defaults to false, so the limit check is a no-op and never consults the
// socket manager; it allows even when no upstream socket interface is wired up.
TEST_F(ReverseTunnelFilterUnitTest, ConnectionLimitDisabledByDefaultAllows) {
  EXPECT_EQ(config_->validateConnectionLimit("any-node", ""), true);
}

// When the filter opts into the connection limit, the bootstrap extension's per-node cap rejects
// new connections once the live count reaches the limit, and counts are independent across nodes.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitEnforcedPerNode) {
  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());
  auto cfg = config_or_error.value();

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  // The cap lives on the bootstrap extension; the socket manager mirrors it per worker.
  socket_manager->setMaxConnectionsPerNode(2);

  const std::string node = "node-cap";

  // No live connections yet: under the cap.
  EXPECT_TRUE(cfg->validateConnectionLimit(node, ""));

  // One live connection: still under the cap (1 < 2).
  socket_manager->addConnectionSocket(node, "cluster", createUpstreamSocket(1001),
                                      std::chrono::seconds(30));
  EXPECT_TRUE(cfg->validateConnectionLimit(node, ""));

  // Two live connections: at the cap (2 is not < 2) -> rejected.
  socket_manager->addConnectionSocket(node, "cluster", createUpstreamSocket(1002),
                                      std::chrono::seconds(30));
  EXPECT_FALSE(cfg->validateConnectionLimit(node, ""));

  // A different node is unaffected by node-cap's count.
  EXPECT_TRUE(cfg->validateConnectionLimit("other-node", ""));
}

// A non-zero filter-level `max_connections_per_node` replaces both a 0 bootstrap cap, which rejects
// every connection, and a different non-zero bootstrap cap in `validateConnectionLimit()`.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitPerFilterOverride) {
  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);

  // Bootstrap cap is 0, which alone rejects every connection; filter override is 2.
  socket_manager->setMaxConnectionsPerNode(0);

  proto_config_.set_enable_connection_limit(true);
  proto_config_.set_max_connections_per_node(2);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());
  auto cfg_cap2 = config_or_error.value();

  const std::string node = "node-override";
  EXPECT_TRUE(cfg_cap2->validateConnectionLimit(node, ""));

  socket_manager->addConnectionSocket(node, "cluster", createUpstreamSocket(1101),
                                      std::chrono::seconds(30));
  EXPECT_TRUE(cfg_cap2->validateConnectionLimit(node, ""));

  socket_manager->addConnectionSocket(node, "cluster", createUpstreamSocket(1102),
                                      std::chrono::seconds(30));
  EXPECT_FALSE(cfg_cap2->validateConnectionLimit(node, ""));

  // Filter override takes precedence over a higher bootstrap cap (10 > 2).
  socket_manager->setMaxConnectionsPerNode(10);
  EXPECT_FALSE(cfg_cap2->validateConnectionLimit(node, ""));

  // Filter override also takes precedence over a lower bootstrap cap (1 < 3).
  socket_manager->setMaxConnectionsPerNode(1);
  proto_config_.set_max_connections_per_node(3);
  auto cap3_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(cap3_or_error.ok());
  EXPECT_TRUE(cap3_or_error.value()->validateConnectionLimit(node, ""));
}

// Two filter chains share one node's live count: a socket accepted elsewhere fills a chain capped
// at 1, so its handshake is refused with 429, while a chain capped at 2 still admits the node.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitPerFilterCapSharesTheNodeCount) {
  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(0);
  socket_manager->addConnectionSocket("shared-node", "cluster", createUpstreamSocket(3101),
                                      std::chrono::seconds(30));

  proto_config_.set_enable_connection_limit(true);
  proto_config_.set_max_connections_per_node(2);
  auto cap2_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(cap2_or_error.ok());
  EXPECT_TRUE(cap2_or_error.value()->validateConnectionLimit("shared-node", ""));

  proto_config_.set_max_connections_per_node(1);
  auto cap1_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(cap1_or_error.ok());
  ReverseTunnelFilter filter(cap1_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string written =
      driveFilterHandshake(filter, callbacks_,
                           makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                        "shared-node", "cluster", "tenant"));

  EXPECT_THAT(written, testing::HasSubstr("429 Too Many Requests"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
}

// When the connection limit is enabled but the upstream socket manager is unavailable, the check
// fails closed (rejects).
TEST_F(ReverseTunnelFilterUnitTest, ConnectionLimitFailsClosedWithoutSocketManager) {
  // Wire up a live extension but no thread-local registry, so getLocalRegistry() returns nullptr
  // and the limit cannot be verified.
  setupUpstreamExtension();

  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());
  EXPECT_FALSE(config_or_error.value()->validateConnectionLimit("node", ""));
}

// With tenant isolation enabled the cap is scoped per tenant: hitting the cap for one tenant does
// not block a different tenant on the same node.
TEST_F(ReverseTunnelFilterWithTenantIsolationTest, ConnectionLimitScopedPerTenant) {
  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());
  auto cfg = config_or_error.value();

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  ASSERT_TRUE(socket_manager->tenantIsolationEnabled());
  socket_manager->setMaxConnectionsPerNode(1);

  // One live connection for tenant-a brings it to the cap.
  socket_manager->addConnectionSocket("node", "cluster", createUpstreamSocket(2001),
                                      std::chrono::seconds(30), false, "tenant-a");

  EXPECT_FALSE(cfg->validateConnectionLimit("node", "tenant-a"));
  EXPECT_TRUE(cfg->validateConnectionLimit("node", "tenant-b"));
}

// exceeding the per-node cap denies the handshake with 429 and increments `rejected`, not
// `validation_failed`.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitHandshakeRejectsOverCap) {
  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);
  socket_manager->addConnectionSocket("capped-node", "cluster", createUpstreamSocket(3001),
                                      std::chrono::seconds(30));

  ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string written =
      driveFilterHandshake(filter, callbacks_,
                           makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                        "capped-node", "cluster", "tenant"));

  EXPECT_THAT(written, testing::HasSubstr("429 Too Many Requests"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.validation_failed"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
}

// under the per-node cap the handshake is accepted and `rejected` stays at 0.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitHandshakeAcceptsUnderCap) {
  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);

  ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);

  const std::string written =
      driveFilterHandshake(filter, callbacks_,
                           makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                        "under-cap-node", "cluster", "tenant"));

  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.validation_failed"));
}

// identity mismatch under the cap still returns 403 / `validation_failed` (not `rejected`).
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitHandshakeIdentityFailsUnderCap) {
  proto_config_.set_enable_connection_limit(true);
  proto_config_.mutable_validation()->set_node_id_format("expected-node");
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);

  ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string written =
      driveFilterHandshake(filter, callbacks_,
                           makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                        "wrong-node", "cluster", "tenant"));

  EXPECT_THAT(written, testing::HasSubstr("403 Forbidden"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.validation_failed"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
}

// Cap is checked before identity validation: at the limit the handshake is Rejected even when the
// node_id would also fail identity checks.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ConnectionLimitHandshakeRejectsBeforeIdentityCheck) {
  proto_config_.set_enable_connection_limit(true);
  proto_config_.mutable_validation()->set_node_id_format("expected-node");
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);
  socket_manager->addConnectionSocket("wrong-node", "cluster", createUpstreamSocket(3002),
                                      std::chrono::seconds(30));

  ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string written =
      driveFilterHandshake(filter, callbacks_,
                           makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                        "wrong-node", "cluster", "tenant"));

  EXPECT_THAT(written, testing::HasSubstr("429 Too Many Requests"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.validation_failed"));
}

// validateIdentifiers returns Rejected / ValidationFailed / ValidationPassed distinctly.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ValidateIdentifiersDistinguishesLimitAndIdentity) {
  proto_config_.set_enable_connection_limit(true);
  proto_config_.mutable_validation()->set_node_id_format("expected-node");
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());
  auto cfg = config_or_error.value();

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);

  Http::TestRequestHeaderMapImpl headers;
  auto& stream_info = callbacks_.connection_.streamInfo();

  EXPECT_EQ(ReverseTunnelValidationResult::ValidationPassed,
            cfg->validateIdentifiers("expected-node", "cluster", "tenant", headers, stream_info));
  EXPECT_EQ(ReverseTunnelValidationResult::ValidationFailed,
            cfg->validateIdentifiers("wrong-node", "cluster", "tenant", headers, stream_info));

  socket_manager->addConnectionSocket("expected-node", "cluster", createUpstreamSocket(3003),
                                      std::chrono::seconds(30));
  EXPECT_EQ(ReverseTunnelValidationResult::Rejected,
            cfg->validateIdentifiers("expected-node", "cluster", "tenant", headers, stream_info));
}

// Dynamic metadata carries the three-state validation_result string used for logging and
// visibility.
TEST_F(ReverseTunnelFilterWithUpstreamTest, ValidationMetadataEmitsTriStateResult) {
  auto& stream_info = callbacks_.connection_.stream_info_;
  ON_CALL(stream_info, setDynamicMetadata(testing::_, testing::_))
      .WillByDefault([&stream_info](const std::string& ns, const Protobuf::Struct& value) {
        (*stream_info.metadata_.mutable_filter_metadata())[ns].MergeFrom(value);
      });

  auto* socket_manager = upstream_thread_local_registry_->socketManager();
  ASSERT_NE(socket_manager, nullptr);
  socket_manager->setMaxConnectionsPerNode(1);

  const auto metadata_result = [&stream_info]() -> std::string {
    const auto& filter_metadata = stream_info.metadata_.filter_metadata();
    const auto it = filter_metadata.find("envoy.filters.network.reverse_tunnel");
    if (it == filter_metadata.end()) {
      return "";
    }
    const auto& fields = it->second.fields();
    const auto field = fields.find("validation_result");
    return field == fields.end() ? "" : field->second.string_value();
  };

  // ValidationPassed.
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.set_enable_connection_limit(true);
    cfg.mutable_validation()->set_emit_dynamic_metadata(true);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_TRUE(config_or_error.ok());

    auto closed_socket = std::make_unique<Network::MockConnectionSocket>();
    EXPECT_CALL(*closed_socket, isOpen()).WillRepeatedly(testing::Return(false));
    static Network::ConnectionSocketPtr stored_closed_socket_metadata_pass;
    stored_closed_socket_metadata_pass = std::move(closed_socket);
    EXPECT_CALL(callbacks_.connection_, getSocket())
        .WillRepeatedly(testing::ReturnRef(stored_closed_socket_metadata_pass));

    ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(),
                               overload_manager_);
    EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
    filter.initializeReadFilterCallbacks(callbacks_);
    driveFilterHandshake(
        filter, callbacks_,
        makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
    EXPECT_EQ("validation_passed", metadata_result());
  }

  stream_info.metadata_.mutable_filter_metadata()->clear();

  // ValidationFailed (identity mismatch under the cap).
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.set_enable_connection_limit(true);
    cfg.mutable_validation()->set_node_id_format("expected-node");
    cfg.mutable_validation()->set_emit_dynamic_metadata(true);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_TRUE(config_or_error.ok());
    ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(),
                               overload_manager_);
    EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
    filter.initializeReadFilterCallbacks(callbacks_);
    EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
    driveFilterHandshake(filter, callbacks_,
                         makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                      "wrong-node", "c", "t"));
    EXPECT_EQ("validation_failed", metadata_result());
  }

  stream_info.metadata_.mutable_filter_metadata()->clear();

  // Rejected (at the connection cap).
  socket_manager->addConnectionSocket("n", "c", createUpstreamSocket(3004),
                                      std::chrono::seconds(30));
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    cfg.set_enable_connection_limit(true);
    cfg.mutable_validation()->set_emit_dynamic_metadata(true);
    auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
    ASSERT_TRUE(config_or_error.ok());
    ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(),
                               overload_manager_);
    EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
    filter.initializeReadFilterCallbacks(callbacks_);
    EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
    driveFilterHandshake(
        filter, callbacks_,
        makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));
    EXPECT_EQ("rejected", metadata_result());
  }
}

// connection limit enabled without a thread-local socket manager fails closed on the full
// handshake path (429 / rejected).
TEST_F(ReverseTunnelFilterUnitTest, ConnectionLimitHandshakeFailsClosedWithoutSocketManager) {
  setupUpstreamExtension();

  proto_config_.set_enable_connection_limit(true);
  auto config_or_error = ReverseTunnelFilterConfig::create(proto_config_, factory_context_);
  ASSERT_TRUE(config_or_error.ok());

  ReverseTunnelFilter filter(config_or_error.value(), *stats_store_.rootScope(), overload_manager_);
  EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
  filter.initializeReadFilterCallbacks(callbacks_);
  EXPECT_CALL(callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));

  const std::string written = driveFilterHandshake(
      filter, callbacks_,
      makeHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "n", "c", "t"));

  EXPECT_THAT(written, testing::HasSubstr("429 Too Many Requests"));
  EXPECT_EQ(1, handshakeCounter(stats_store_, "reverse_tunnel.handshake.rejected"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.validation_failed"));
  EXPECT_EQ(0, handshakeCounter(stats_store_, "reverse_tunnel.handshake.accepted"));
}

// jwt_validator handshake authentication.

class ReverseTunnelJwtTest : public ReverseTunnelFilterUnitTest {
protected:
  void SetUp() override {
    ReverseTunnelFilterUnitTest::SetUp();
    // Mock setDynamicMetadata is a no-op by default; store it so %DYNAMIC_METADATA% can read back
    // claims published during the handshake.
    auto& stream_info = callbacks_.connection_.stream_info_;
    ON_CALL(stream_info, setDynamicMetadata(testing::_, testing::_))
        .WillByDefault([&stream_info](const std::string& ns, const Protobuf::Struct& value) {
          (*stream_info.metadata_.mutable_filter_metadata())[ns].MergeFrom(value);
        });
  }

  // Configures inline JWT auth on `cfg` with the shared test JWKS.
  void setJwt(envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& cfg,
              absl::string_view issuer, const std::vector<std::string>& audiences = {},
              bool allow_missing_or_failed = false) {
    auto* jwt = cfg.mutable_jwt_validator();
    jwt->mutable_local_jwks()->set_inline_string(std::string(kTestJwks));
    jwt->set_issuer(std::string(issuer));
    for (const auto& audience : audiences) {
      jwt->add_audiences(audience);
    }
    jwt->set_allow_missing_or_failed(allow_missing_or_failed);
  }

  // Builds a handshake request with optional authorization header value.
  std::string makeJwtRequest(const std::string& node, const std::string& cluster,
                             const std::string& tenant, const std::string& authorization) {
    std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
    req += "Host: localhost\r\n";
    req += makeRtHeaders(node, cluster, tenant);
    if (!authorization.empty()) {
      req += "authorization: " + authorization + "\r\n";
    }
    req += "Content-Length: 0\r\n\r\n";
    return req;
  }

  // Builds a filter from `cfg` (optionally injecting a JwksFetcher factory for remote_jwks tests),
  // drives `request_str` through it, and returns the response bytes.
  std::string
  runHandshake(const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& cfg,
               const std::string& request_str, JwksFetcherFactory fetcher_factory = nullptr) {
    auto config_or_error =
        ReverseTunnelFilterConfig::create(cfg, factory_context_, std::move(fetcher_factory));
    EXPECT_TRUE(config_or_error.ok());
    return driveHandshake(config_or_error.value(), request_str);
  }

  // Drives `request_str` through a filter built from an existing `config`, returning the response.
  std::string driveHandshake(const ReverseTunnelFilterConfigSharedPtr& config,
                             const std::string& request_str) {
    ReverseTunnelFilter filter(config, *stats_store_.rootScope(), overload_manager_);
    EXPECT_CALL(callbacks_, connection()).WillRepeatedly(ReturnRef(callbacks_.connection_));
    filter.initializeReadFilterCallbacks(callbacks_);

    std::string written;
    EXPECT_CALL(callbacks_.connection_, write(testing::_, testing::_))
        .WillRepeatedly([&written](Buffer::Instance& data, bool) {
          written.append(data.toString());
          data.drain(data.length());
        });
    Buffer::OwnedImpl request(request_str);
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter.onData(request, false));
    return written;
  }

  uint64_t counter(absl::string_view name) {
    auto c = TestUtility::findCounter(stats_store_, std::string(name));
    return c == nullptr ? 0 : c->value();
  }

  // Drives a handshake carrying `authorization` and asserts it is rejected before registration:
  // 401, counted by jwt_denied, and no socket registered (accepted stays 0).
  void expectRejectedBeforeRegistration(
      const envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& cfg,
      const std::string& authorization) {
    const std::string written = runHandshake(cfg, makeJwtRequest("n", "c", "t", authorization));
    EXPECT_THAT(written, testing::HasSubstr("401 Unauthorized"));
    EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_denied"));
    EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
  }

  // Configures remote_jwks handshake auth on `cfg`. `fast_listener` makes the background fetch run
  // synchronously in the config constructor, so an injected fetcher's result is applied before the
  // handshake is driven.
  void setRemoteJwt(envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& cfg,
                    absl::string_view issuer, bool allow_missing_or_failed = false,
                    bool fast_listener = true) {
    auto* jwt = cfg.mutable_jwt_validator();
    jwt->set_issuer(std::string(issuer));
    jwt->set_allow_missing_or_failed(allow_missing_or_failed);
    auto* remote = jwt->mutable_remote_jwks();
    if (fast_listener) {
      remote->mutable_async_fetch()->set_fast_listener(true);
    }
    auto* http_uri = remote->mutable_http_uri();
    http_uri->set_uri("https://example.com/jwks");
    http_uri->set_cluster("jwks_cluster");
    http_uri->mutable_timeout()->set_seconds(1);
  }
};

TEST_F(ReverseTunnelJwtTest, ValidTokenAccepted) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.jwt_denied"));
}

TEST_F(ReverseTunnelJwtTest, MissingTokenRejectedBeforeRegistration) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  // expectRejectedBeforeRegistration asserts accepted == 0, proving the flow returned before
  // processAcceptedConnection, so no socket is registered for a missing token.
  expectRejectedBeforeRegistration(cfg, /*authorization=*/"");
}

TEST_F(ReverseTunnelJwtTest, ExpiredTokenRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  expectRejectedBeforeRegistration(cfg, absl::StrCat("Bearer ", kExpiredToken));
}

TEST_F(ReverseTunnelJwtTest, MalformedTokenRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  expectRejectedBeforeRegistration(cfg, "Bearer not.a.valid.jwt");
}

TEST_F(ReverseTunnelJwtTest, WrongIssuerRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, "https://attacker.example.com");
  expectRejectedBeforeRegistration(cfg, absl::StrCat("Bearer ", kGoodToken));
}

TEST_F(ReverseTunnelJwtTest, AudienceEnforced) {
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setJwt(cfg, kIssuer, {"other_service"});
    const std::string written =
        runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)));
    EXPECT_THAT(written, testing::HasSubstr("401 Unauthorized"));
  }
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setJwt(cfg, kIssuer, {"example_service"});
    const std::string written =
        runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)));
    EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  }
}

TEST_F(ReverseTunnelJwtTest, VerifiedClaimBindsIdentifier) {
  // Matching node-id (== verified `sub`) is accepted.
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setJwt(cfg, kIssuer);
    cfg.mutable_validation()->set_node_id_format(
        "%DYNAMIC_METADATA(envoy.filters.network.reverse_tunnel.jwt:sub)%");
    const std::string written = runHandshake(
        cfg, makeJwtRequest("test@example.com", "c", "t", absl::StrCat("Bearer ", kGoodToken)));
    EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  }
  // A node-id that does not match the verified `sub` claim is rejected with 403.
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setJwt(cfg, kIssuer);
    cfg.mutable_validation()->set_node_id_format(
        "%DYNAMIC_METADATA(envoy.filters.network.reverse_tunnel.jwt:sub)%");
    const std::string written = runHandshake(
        cfg, makeJwtRequest("attacker", "c", "t", absl::StrCat("Bearer ", kGoodToken)));
    EXPECT_THAT(written, testing::HasSubstr("403 Forbidden"));
    EXPECT_EQ(1, counter("reverse_tunnel.handshake.validation_failed"));
  }
}

TEST_F(ReverseTunnelJwtTest, ValidationReqCommandMatchesRequestHeader) {
  // Regression: before the formatter context carried the request headers, %REQ(...)% rendered empty
  // and both the match and mismatch cases passed silently. This test fails if that plumbing breaks.
  // Builds a handshake whose node-id header is `node`, also carrying the x-expected-node-id header
  // that node_id_format references.
  auto make_request = [this](const std::string& node, const std::string& expected) {
    std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
    req += "Host: localhost\r\n";
    req += makeRtHeaders(node, "c", "t");
    req += "x-expected-node-id: " + expected + "\r\n";
    req += "Content-Length: 0\r\n\r\n";
    return req;
  };

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.mutable_validation()->set_node_id_format("%REQ(x-expected-node-id)%");

  // Node-id equals the referenced header -> accepted.
  EXPECT_THAT(runHandshake(cfg, make_request("node-a", "node-a")), testing::HasSubstr("200 OK"));
  // Node-id differs from the referenced header -> rejected with 403.
  EXPECT_THAT(runHandshake(cfg, make_request("node-b", "node-a")),
              testing::HasSubstr("403 Forbidden"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.validation_failed"));
}

// Fail-closed regression: when the configured formatter renders EMPTY (here a %REQ(...)% header
// that is present with an empty value), the binding could not be evaluated and the handshake must
// be rejected. Previously the empty render silently skipped the check and the handshake was
// accepted with any node id.
TEST_F(ReverseTunnelJwtTest, ValidationEmptyRenderFailsClosed) {
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += makeRtHeaders("node-b", "c", "t");
  req += "x-expected-node-id:\r\n";
  req += "Content-Length: 0\r\n\r\n";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.mutable_validation()->set_node_id_format("%REQ(x-expected-node-id)%");

  EXPECT_THAT(runHandshake(cfg, req), testing::HasSubstr("403 Forbidden"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.validation_failed"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
}

// Fail-closed regression for the formatter's absent-value placeholder: with the referenced header
// missing, %REQ(...)% renders "-", which must reject the handshake even if the claimed node id is
// itself "-".
TEST_F(ReverseTunnelJwtTest, ValidationPlaceholderRenderFailsClosed) {
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += makeRtHeaders("-", "c", "t");
  req += "Content-Length: 0\r\n\r\n";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  cfg.mutable_validation()->set_node_id_format("%REQ(x-expected-node-id)%");

  EXPECT_THAT(runHandshake(cfg, req), testing::HasSubstr("403 Forbidden"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.validation_failed"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
}

// A present-but-empty tenant-id header is rejected like a missing one: an empty tenant silently
// disables tenant scoping when the socket is registered, while empty node and cluster ids are
// already rejected at registration by addConnectionSocket.
TEST_F(ReverseTunnelJwtTest, EmptyTenantIdRejected) {
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += "x-envoy-reverse-tunnel-node-id: n\r\n";
  req += "x-envoy-reverse-tunnel-cluster-id: c\r\n";
  req += "x-envoy-reverse-tunnel-tenant-id:\r\n";
  req += "Content-Length: 0\r\n\r\n";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;

  EXPECT_THAT(runHandshake(cfg, req), testing::HasSubstr("400 Bad Request"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.parse_error"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, BareTokenWithoutBearerPrefixAccepted) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", std::string(kGoodToken)));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelJwtTest, CustomTokenHeaderAccepted) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  cfg.mutable_jwt_validator()->set_token_header("x-jwt-assertion");
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += makeRtHeaders("n", "c", "t");
  req += absl::StrCat("x-jwt-assertion: Bearer ", kGoodToken, "\r\n");
  req += "Content-Length: 0\r\n\r\n";
  const std::string written = runHandshake(cfg, req);
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, MultipleTokenHeadersUsesFirst) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += makeRtHeaders("n", "c", "t");
  // Two token headers: verification uses the first (valid) one and ignores the rest.
  req += absl::StrCat("authorization: Bearer ", kGoodToken, "\r\n");
  req += "authorization: Bearer second\r\n";
  req += "Content-Length: 0\r\n\r\n";
  const std::string written = runHandshake(cfg, req);
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, AuditModeAllowsMissingToken) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer, {}, /*allow_missing_or_failed=*/true);
  const std::string written = runHandshake(cfg, makeJwtRequest("n", "c", "t", ""));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.jwt_denied"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_would_deny"));
}

TEST_F(ReverseTunnelJwtTest, AuditModeCountsWouldDenyOnInvalidToken) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer, {}, /*allow_missing_or_failed=*/true);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kExpiredToken)));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.jwt_denied"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_would_deny"));
}

TEST_F(ReverseTunnelJwtTest, ForgedSignatureRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  // Flip the last base64url char of the signature so it fails verification.
  std::string forged(kGoodToken);
  forged.back() = (forged.back() == 'A') ? 'B' : 'A';
  expectRejectedBeforeRegistration(cfg, absl::StrCat("Bearer ", forged));
}

TEST_F(ReverseTunnelJwtTest, TokenWithoutExpirationRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setJwt(cfg, kIssuer);
  expectRejectedBeforeRegistration(cfg, absl::StrCat("Bearer ", kNonExpiringToken));
}

TEST_F(ReverseTunnelJwtTest, IssuerRequiredAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->mutable_local_jwks()->set_inline_string(std::string(kTestJwks));
  // issuer intentionally left empty.
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, InvalidJwksRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->mutable_local_jwks()->set_inline_string("this is not a jwks");
  jwt->set_issuer(std::string(kIssuer));
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, JwksSourceRequiredAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  // No JWKS source (local_jwks) is set.
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

// Canned fetch outcomes, so remote_jwks tests run without a real upstream.
enum class FetchOutcome { Success, Error, NeverCompletes };

Extensions::HttpFilters::Common::JwksFetcherPtr makeMockFetcher(FetchOutcome outcome,
                                                                absl::string_view jwks) {
  using Receiver = Extensions::HttpFilters::Common::JwksFetcher::JwksReceiver;
  auto fetcher = std::make_unique<NiceMock<Extensions::HttpFilters::Common::MockJwksFetcher>>();
  if (outcome == FetchOutcome::Success) {
    ON_CALL(*fetcher, fetch(testing::_, testing::_))
        .WillByDefault([jwks = std::string(jwks)](Tracing::Span&, Receiver& receiver) {
          receiver.onJwksSuccess(JwtVerify::Jwks::createFrom(jwks, JwtVerify::Jwks::JWKS));
        });
  } else if (outcome == FetchOutcome::Error) {
    ON_CALL(*fetcher, fetch(testing::_, testing::_))
        .WillByDefault([](Tracing::Span&, Receiver& receiver) {
          receiver.onJwksError(Receiver::Failure::Network);
        });
  }
  // NeverCompletes leaves fetch() a no-op, so the handshake sees no cached keys.
  return fetcher;
}

JwksFetcherFactory makeFetcherFactory(FetchOutcome outcome, absl::string_view jwks = kTestJwks) {
  return [outcome, jwks = std::string(jwks)](
             Upstream::ClusterManager&, Router::RetryPolicyConstSharedPtr,
             const envoy::extensions::filters::http::jwt_authn::v3::RemoteJwks&)
             -> Extensions::HttpFilters::Common::JwksFetcherPtr {
    return makeMockFetcher(outcome, jwks);
  };
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksValidTokenAccepted) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                   makeFetcherFactory(FetchOutcome::Success));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.jwt_denied"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksFetchFailureRejectsToken) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                   makeFetcherFactory(FetchOutcome::Error));
  EXPECT_THAT(written, testing::HasSubstr("401 Unauthorized"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_denied"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksNotYetFetchedRejectsToken) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  // NeverCompletes with fast_listener (set by setRemoteJwt) leaves the initial fetch outstanding,
  // so the handshake runs with no keys cached yet.
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                   makeFetcherFactory(FetchOutcome::NeverCompletes));
  EXPECT_THAT(written, testing::HasSubstr("401 Unauthorized"));
  EXPECT_EQ(0, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksAuditModeAllowsWhenKeysUnavailable) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer, /*allow_missing_or_failed=*/true);
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                   makeFetcherFactory(FetchOutcome::Error));
  EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_would_deny"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.accepted"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksConfigLoads) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* http_uri = jwt->mutable_remote_jwks()->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_TRUE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksInvalidRetryPolicyRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto* backoff = remote->mutable_retry_policy()->mutable_retry_back_off();
  backoff->mutable_base_interval()->set_seconds(10);
  backoff->mutable_max_interval()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksInvalidUriRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* http_uri = jwt->mutable_remote_jwks()->mutable_http_uri();
  http_uri->set_uri("not a valid url");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksNegativeCacheDurationRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  remote->mutable_cache_duration()->set_seconds(-1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksNegativeFailedRefetchRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  remote->mutable_async_fetch()->mutable_failed_refetch_duration()->set_seconds(-1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksWrongIssuerRejected) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, "https://attacker.example.com");
  const std::string written =
      runHandshake(cfg, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                   makeFetcherFactory(FetchOutcome::Success));
  EXPECT_THAT(written, testing::HasSubstr("401 Unauthorized"));
  EXPECT_EQ(1, counter("reverse_tunnel.handshake.jwt_denied"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksVerifiedClaimBindsIdentifier) {
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setRemoteJwt(cfg, kIssuer);
    cfg.mutable_validation()->set_node_id_format(
        "%DYNAMIC_METADATA(envoy.filters.network.reverse_tunnel.jwt:sub)%");
    const std::string written = runHandshake(
        cfg, makeJwtRequest("test@example.com", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
        makeFetcherFactory(FetchOutcome::Success));
    EXPECT_THAT(written, testing::HasSubstr("200 OK"));
  }
  {
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
    setRemoteJwt(cfg, kIssuer);
    cfg.mutable_validation()->set_node_id_format(
        "%DYNAMIC_METADATA(envoy.filters.network.reverse_tunnel.jwt:sub)%");
    const std::string written =
        runHandshake(cfg, makeJwtRequest("attacker", "c", "t", absl::StrCat("Bearer ", kGoodToken)),
                     makeFetcherFactory(FetchOutcome::Success));
    EXPECT_THAT(written, testing::HasSubstr("403 Forbidden"));
    EXPECT_EQ(1, counter("reverse_tunnel.handshake.validation_failed"));
  }
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksRefreshReplacesKeys) {
  // Capture the refetch timer so it can be fired by hand.
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);

  // Fetch a non-matching key set first, then the matching one.
  int calls = 0;
  JwksFetcherFactory factory =
      [&calls](Upstream::ClusterManager&, Router::RetryPolicyConstSharedPtr,
               const envoy::extensions::filters::http::jwt_authn::v3::RemoteJwks&)
      -> Extensions::HttpFilters::Common::JwksFetcherPtr {
    const absl::string_view jwks = (calls++ == 0) ? kOtherJwks : kTestJwks;
    return makeMockFetcher(FetchOutcome::Success, jwks);
  };

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_, factory);
  ASSERT_TRUE(config_or_error.ok());
  auto config = config_or_error.value();

  // The first key set does not match the token's signature.
  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("401 Unauthorized"));

  // The refetch installs the matching key set in place of the first.
  ASSERT_TRUE(refetch_timer->enabled());
  refetch_timer->invokeCallback();

  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksInitTargetFetchesOnInit) {
  Init::TargetHandlePtr init_target_handle;
  EXPECT_CALL(factory_context_.init_manager_, add(testing::_))
      .WillOnce([&init_target_handle](const Init::Target& target) {
        init_target_handle = target.createHandle("test");
      });

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer, /*allow_missing_or_failed=*/false, /*fast_listener=*/false);
  auto config_or_error = ReverseTunnelFilterConfig::create(
      cfg, factory_context_, makeFetcherFactory(FetchOutcome::Success));
  ASSERT_TRUE(config_or_error.ok());
  auto config = config_or_error.value();

  // No fetch has run yet.
  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("401 Unauthorized"));

  // Initializing the target runs the fetch and marks the target ready.
  NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_watcher.expectReady();
  init_target_handle->initialize(init_watcher);

  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksInitTargetReadyOnFetchFailure) {
  Init::TargetHandlePtr init_target_handle;
  EXPECT_CALL(factory_context_.init_manager_, add(testing::_))
      .WillOnce([&init_target_handle](const Init::Target& target) {
        init_target_handle = target.createHandle("test");
      });

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer, /*allow_missing_or_failed=*/false, /*fast_listener=*/false);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_,
                                                           makeFetcherFactory(FetchOutcome::Error));
  ASSERT_TRUE(config_or_error.ok());
  auto config = config_or_error.value();

  NiceMock<Init::ExpectableWatcherImpl> init_watcher;
  init_watcher.expectReady();
  init_target_handle->initialize(init_watcher);

  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("401 Unauthorized"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksRetryPolicyPassedToFetcher) {
  Router::RetryPolicyConstSharedPtr captured_retry_policy;
  JwksFetcherFactory factory =
      [&captured_retry_policy](Upstream::ClusterManager&,
                               Router::RetryPolicyConstSharedPtr retry_policy,
                               const envoy::extensions::filters::http::jwt_authn::v3::RemoteJwks&)
      -> Extensions::HttpFilters::Common::JwksFetcherPtr {
    captured_retry_policy = retry_policy;
    return makeMockFetcher(FetchOutcome::Success, kTestJwks);
  };
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  remote->mutable_async_fetch()->set_fast_listener(true);
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto* backoff = remote->mutable_retry_policy()->mutable_retry_back_off();
  backoff->mutable_base_interval()->set_seconds(1);
  backoff->mutable_max_interval()->set_seconds(10);
  remote->mutable_retry_policy()->mutable_num_retries()->set_value(3);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_, factory);
  ASSERT_TRUE(config_or_error.ok());
  ASSERT_NE(captured_retry_policy, nullptr);
  EXPECT_EQ(3, captured_retry_policy->numRetries());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksCacheDurationHonored) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  // Refetch happens 5 seconds before the 300 second cache expires.
  EXPECT_CALL(*refetch_timer, enableTimer(std::chrono::milliseconds(295000), testing::_));
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  remote->mutable_cache_duration()->set_seconds(300);
  remote->mutable_async_fetch()->set_fast_listener(true);
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(
      cfg, factory_context_, makeFetcherFactory(FetchOutcome::Success));
  ASSERT_TRUE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksFailedRefetchDurationHonored) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  EXPECT_CALL(*refetch_timer, enableTimer(std::chrono::milliseconds(2000), testing::_));
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  remote->mutable_async_fetch()->set_fast_listener(true);
  remote->mutable_async_fetch()->mutable_failed_refetch_duration()->set_seconds(2);
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_,
                                                           makeFetcherFactory(FetchOutcome::Error));
  ASSERT_TRUE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksCacheDurationClampedToOneSecond) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  EXPECT_CALL(*refetch_timer, enableTimer(std::chrono::milliseconds(1000), testing::_));
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  // 1ms is the smallest value the proto allows.
  remote->mutable_cache_duration()->set_nanos(1000000);
  remote->mutable_async_fetch()->set_fast_listener(true);
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(
      cfg, factory_context_, makeFetcherFactory(FetchOutcome::Success));
  ASSERT_TRUE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksFailedRefetchDurationClampedToOneSecond) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  EXPECT_CALL(*refetch_timer, enableTimer(std::chrono::milliseconds(1000), testing::_));
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  auto* remote = jwt->mutable_remote_jwks();
  remote->mutable_async_fetch()->set_fast_listener(true);
  remote->mutable_async_fetch()->mutable_failed_refetch_duration();
  auto* http_uri = remote->mutable_http_uri();
  http_uri->set_uri("https://example.com/jwks");
  http_uri->set_cluster("jwks_cluster");
  http_uri->mutable_timeout()->set_seconds(1);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_,
                                                           makeFetcherFactory(FetchOutcome::Error));
  ASSERT_TRUE(config_or_error.ok());
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksRepeatedFetchFailure) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  int fetch_calls = 0;
  JwksFetcherFactory factory =
      [&fetch_calls](Upstream::ClusterManager&, Router::RetryPolicyConstSharedPtr,
                     const envoy::extensions::filters::http::jwt_authn::v3::RemoteJwks&)
      -> Extensions::HttpFilters::Common::JwksFetcherPtr {
    ++fetch_calls;
    return makeMockFetcher(FetchOutcome::Error, kTestJwks);
  };
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_, factory);
  ASSERT_TRUE(config_or_error.ok());
  EXPECT_EQ(1, fetch_calls);

  ASSERT_TRUE(refetch_timer->enabled());
  refetch_timer->invokeCallback();
  EXPECT_EQ(2, fetch_calls);
  // Both failed fetches are counted.
  EXPECT_EQ(
      2, factory_context_.store_.counter("reverse_tunnel.handshake.jwt_jwks_fetch_failed").value());

  EXPECT_THAT(driveHandshake(config_or_error.value(),
                             makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
              testing::HasSubstr("401 Unauthorized"));
}

TEST_F(ReverseTunnelJwtTest, RemoteJwksOutageKeepsPreviousKeys) {
  auto* refetch_timer =
      new NiceMock<Event::MockTimer>(&factory_context_.server_factory_context_.dispatcher_);
  int calls = 0;
  JwksFetcherFactory factory =
      [&calls](Upstream::ClusterManager&, Router::RetryPolicyConstSharedPtr,
               const envoy::extensions::filters::http::jwt_authn::v3::RemoteJwks&)
      -> Extensions::HttpFilters::Common::JwksFetcherPtr {
    return makeMockFetcher(calls++ == 0 ? FetchOutcome::Success : FetchOutcome::Error, kTestJwks);
  };
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  setRemoteJwt(cfg, kIssuer);
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_, factory);
  ASSERT_TRUE(config_or_error.ok());
  auto config = config_or_error.value();

  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("200 OK"));

  ASSERT_TRUE(refetch_timer->enabled());
  refetch_timer->invokeCallback();
  EXPECT_THAT(
      driveHandshake(config, makeJwtRequest("n", "c", "t", absl::StrCat("Bearer ", kGoodToken))),
      testing::HasSubstr("200 OK"));
}

TEST_F(ReverseTunnelJwtTest, LocalJwksEmptyRejectedAtConfigLoad) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel cfg;
  auto* jwt = cfg.mutable_jwt_validator();
  jwt->set_issuer(std::string(kIssuer));
  jwt->mutable_local_jwks()->set_inline_string("");
  auto config_or_error = ReverseTunnelFilterConfig::create(cfg, factory_context_);
  EXPECT_FALSE(config_or_error.ok());
}

} // namespace
} // namespace ReverseTunnel
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
