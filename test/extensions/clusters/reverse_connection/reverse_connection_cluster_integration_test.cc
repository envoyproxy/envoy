
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/downstream_socket_interface/v3/downstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/extensions/filters/http/lua/v3/lua.pb.h"
#include "envoy/extensions/filters/network/reverse_tunnel/v3/drain_aware_hcm.pb.h"
#include "envoy/extensions/filters/network/reverse_tunnel/v3/reverse_tunnel.pb.h"
#include "envoy/extensions/transport_sockets/internal_upstream/v3/internal_upstream.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/extensions/upstreams/http/reverse_tunnel/v3/reverse_tunnel_codec.pb.h"
#include "envoy/extensions/upstreams/http/v3/http_protocol_options.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/protobuf/protobuf.h"

#include "test/integration/http_integration.h"
#include "test/integration/utility.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_split.h"
#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
using testing::HasSubstr;
namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace ReverseConnection {
namespace {

class ReverseConnectionClusterIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  ReverseConnectionClusterIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam(), ConfigHelper::httpProxyConfig()) {}

  void initialize() override {
    // Set up one fake upstream for the final destination service.
    setUpstreamCount(1);

    // Configure HTTP/2 for upstream to support concurrent requests on a single connection.
    setUpstreamProtocol(Http::CodecType::HTTP2);

    // Add bootstrap extensions required for reverse tunnel functionality.
    config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.upstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.upstream_socket_interface.v3.UpstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
)EOF");

    config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.downstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
)EOF");

    // Call parent initialize to complete setup.
    HttpIntegrationTest::initialize();
  }

  void TearDown() override { cleanupLdsConnection(); }

protected:
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::debug);

  // Loopback ports reserved for reverse tunnel listeners, held open for the test lifetime.
  std::vector<Network::SocketPtr> reserved_tunnel_sockets_;

  // Reserve a free loopback port and hold the bound socket for the test lifetime. The responder
  // tunnel listener and the initiator's static tunnel_cluster share this port, and the reservation
  // keeps the OS from handing it to another test running in parallel. The socket is bound with
  // SO_REUSEPORT and never listens, so the real listener binds the same port and the reservation
  // never receives a connection.
  uint32_t reserveTunnelListenerPort() {
    auto addr_and_socket =
        Network::Test::bindFreeLoopbackPort(version_, Network::Socket::Type::Stream,
                                            /*reuse_port=*/true);
    const uint32_t port = addr_and_socket.first->ip()->port();
    reserved_tunnel_sockets_.push_back(std::move(addr_and_socket.second));
    return port;
  }

  std::string loopbackAddress() const {
    return GetParam() == Network::Address::IpVersion::v4 ? "127.0.0.1" : "::1";
  }

  std::string formattedTunnelAddress(uint32_t tunnel_listener_port) const {
    const std::string loopback_addr = loopbackAddress();
    if (GetParam() == Network::Address::IpVersion::v6) {
      return fmt::format("[{}]:{}", loopback_addr, tunnel_listener_port);
    }
    return fmt::format("{}:{}", loopback_addr, tunnel_listener_port);
  }

  // LDS support for dynamic listener management.
  struct FakeUpstreamInfo {
    FakeHttpConnectionPtr connection_;
    FakeStreamPtr stream_;
  };

  FakeUpstreamInfo lds_upstream_info_;

  void createLdsStream() {
    if (lds_upstream_info_.connection_ == nullptr) {
      ASSERT_TRUE(fake_upstreams_.back()->waitForHttpConnection(*dispatcher_,
                                                                lds_upstream_info_.connection_));
    }
    ASSERT_TRUE(
        lds_upstream_info_.connection_->waitForNewStream(*dispatcher_, lds_upstream_info_.stream_));
    lds_upstream_info_.stream_->startGrpcStream();
  }

  void sendLdsResponse(const std::vector<envoy::config::listener::v3::Listener>& listener_configs,
                       const std::string& version) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_type_url(Config::TestTypeUrl::get().Listener);
    for (const auto& listener_config : listener_configs) {
      std::ignore = response.add_resources()->PackFrom(listener_config);
    }
    ASSERT_NE(nullptr, lds_upstream_info_.stream_);
    lds_upstream_info_.stream_->sendGrpcMessage(response);
  }

  // Close the LDS stream and connection before the fixture tears down. Envoy may still be sending
  // discovery requests (e.g. a NACK) on the fake upstream thread, so destroying the FakeStream
  // without this races with that thread.
  void cleanupLdsConnection() {
    // Return early if no LDS connection or stream was created, or if already cleaned up. This
    // ensures idempotency when called from both test bodies and TearDown(), avoids compounding
    // sleep overhead from advanceTimeWait() in real time across non-LDS tests, and prevents
    // advancing simulated clocks when there are no LDS worker closures to drain.
    if (lds_upstream_info_.stream_ == nullptr && lds_upstream_info_.connection_ == nullptr) {
      return;
    }
    if (lds_upstream_info_.stream_) {
      lds_upstream_info_.stream_->finishGrpcStream(Grpc::Status::Ok);
    }
    if (lds_upstream_info_.connection_) {
      AssertionResult result = lds_upstream_info_.connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = lds_upstream_info_.connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
    }
    // Allow worker threads time to process the stream closure before destroying objects.
    timeSystem().advanceTimeWait(std::chrono::milliseconds(100));
    lds_upstream_info_.stream_.reset();
    lds_upstream_info_.connection_.reset();
  }

  // Helper function to configure reverse tunnel setup.
  using TunnelClusterModifier = std::function<void(envoy::config::cluster::v3::Cluster*)>;
  using TunnelListenerModifier = std::function<void(envoy::config::listener::v3::FilterChain*)>;

  void configureReverseTunnelSetup(envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                                   const std::string& loopback_addr, uint32_t tunnel_listener_port,
                                   const std::string& node_id = "test-node-id",
                                   const std::string& cluster_id = "test-cluster-id",
                                   const std::string& tenant_id = "test-tenant-id",
                                   TunnelClusterModifier tunnel_cluster_modifier = nullptr,
                                   TunnelListenerModifier tunnel_listener_modifier = nullptr,
                                   bool add_lua_host_id_filter = true,
                                   uint32_t ping_interval_seconds = 60) {

    // Clear existing listeners, but keep cluster_0 which will be auto-populated with
    // fake_upstreams_[0].
    bootstrap.mutable_static_resources()->clear_listeners();

    // Ensure admin interface is configured.
    if (!bootstrap.has_admin()) {
      auto* admin = bootstrap.mutable_admin();
      auto* admin_address = admin->mutable_address()->mutable_socket_address();
      admin_address->set_address(loopback_addr);
      admin_address->set_port_value(0); // Use ephemeral port
    }

    // Create the upstream tunnel listener that accepts reverse tunnel handshake connections.
    auto* tunnel_listener = bootstrap.mutable_static_resources()->add_listeners();
    tunnel_listener->set_name("tunnel_listener");
    tunnel_listener->mutable_address()->mutable_socket_address()->set_address(loopback_addr);
    tunnel_listener->mutable_address()->mutable_socket_address()->set_port_value(
        tunnel_listener_port);

    auto* tunnel_chain = tunnel_listener->add_filter_chains();

    // Allow caller to modify filter chain (e.g., add TLS transport socket).
    if (tunnel_listener_modifier) {
      tunnel_listener_modifier(tunnel_chain);
    }

    auto* rt_filter = tunnel_chain->add_filters();
    rt_filter->set_name("envoy.filters.network.reverse_tunnel");

    // Configure the reverse tunnel filter.
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
    rt_config.mutable_ping_interval()->set_seconds(ping_interval_seconds);
    rt_config.set_request_path("/reverse_connections/request");
    rt_config.set_request_method(envoy::config::core::v3::GET);
    std::ignore = rt_filter->mutable_typed_config()->PackFrom(rt_config);

    // Create the upstream egress listener that accepts client HTTP connections and routes
    // traffic to the reverse connection cluster.
    auto* egress_listener = bootstrap.mutable_static_resources()->add_listeners();
    egress_listener->set_name("egress_listener");
    auto* egress_address = egress_listener->mutable_address()->mutable_socket_address();
    egress_address->set_address(loopback_addr);
    egress_address->set_port_value(0); // Use ephemeral port assigned by OS.

    auto* egress_chain = egress_listener->add_filter_chains();
    auto* egress_hcm_filter = egress_chain->add_filters();
    egress_hcm_filter->set_name("envoy.filters.network.http_connection_manager");

    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
        egress_hcm;
    egress_hcm.set_stat_prefix("egress_http");
    egress_hcm.set_codec_type(envoy::extensions::filters::network::http_connection_manager::v3::
                                  HttpConnectionManager::AUTO);

    auto* egress_route_config = egress_hcm.mutable_route_config();
    egress_route_config->set_name("local_route");
    auto* egress_virtual_host = egress_route_config->add_virtual_hosts();
    egress_virtual_host->set_name("backend");
    egress_virtual_host->add_domains("*");

    auto* egress_route = egress_virtual_host->add_routes();
    egress_route->mutable_match()->set_prefix("/");
    egress_route->mutable_route()->set_cluster("reverse_connection_cluster");

    // Retry transient reverse tunnel checkout failures so data requests are deterministic while a
    // freshly reconnected tunnel is still being registered.
    auto* retry_policy = egress_route->mutable_route()->mutable_retry_policy();
    retry_policy->set_retry_on("5xx,reset,connect-failure,refused-stream");
    retry_policy->mutable_num_retries()->set_value(3);

    // Add Lua filter to compute x-computed-host-id from request headers.
    if (add_lua_host_id_filter) {
      auto* lua_filter = egress_hcm.add_http_filters();
      lua_filter->set_name("envoy.filters.http.lua");
      envoy::extensions::filters::http::lua::v3::Lua lua_config;
      lua_config.mutable_default_source_code()->set_inline_string(fmt::format(R"(
      function envoy_on_request(request_handle)
        local headers = request_handle:headers()
        local node_id = headers:get("x-node-id")
        local cluster_id = headers:get("x-cluster-id")

        local host_id = ""

        -- Priority 1: x-node-id header
        if node_id then
          host_id = node_id
        -- Priority 2: x-cluster-id header
        elseif cluster_id then
          host_id = cluster_id
        else
          -- Default to {{}} if no headers provided
          host_id = "{}"
        end

        -- Set the computed host ID for the reverse connection cluster
        headers:add("x-computed-host-id", host_id)
      end
    )",
                                                                              node_id));
      std::ignore = lua_filter->mutable_typed_config()->PackFrom(lua_config);
    }

    auto* egress_router = egress_hcm.add_http_filters();
    egress_router->set_name("envoy.filters.http.router");
    std::ignore = egress_router->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());

    std::ignore = egress_hcm_filter->mutable_typed_config()->PackFrom(egress_hcm);

    // Create the upstream reverse connection cluster that looks up cached sockets.
    auto* rc_cluster = bootstrap.mutable_static_resources()->add_clusters();
    rc_cluster->set_name("reverse_connection_cluster");
    rc_cluster->set_lb_policy(envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED);
    rc_cluster->mutable_connect_timeout()->set_seconds(5);

    // Configure the cluster as a reverse connection cluster type.
    auto* cluster_type = rc_cluster->mutable_cluster_type();
    cluster_type->set_name("envoy.clusters.reverse_connection");

    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig rc_config;
    // The host_id_format specifies how to extract the host identifier from the request.
    // This should match the node_id used in the reverse tunnel handshake.
    rc_config.set_host_id_format("%REQ(x-computed-host-id)%");
    rc_config.mutable_cleanup_interval()->set_seconds(60);
    std::ignore = cluster_type->mutable_typed_config()->PackFrom(rc_config);

    // Configure HTTP/2 protocol for the reverse connection cluster.
    envoy::extensions::upstreams::http::v3::HttpProtocolOptions http_options;
    http_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    std::ignore = (*rc_cluster->mutable_typed_extension_protocol_options())
                      ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                          .PackFrom(http_options);

    // Create the downstream initiating listener that establishes reverse tunnel connections
    // using the rc:// address format.
    auto* init_listener = bootstrap.mutable_static_resources()->add_listeners();
    init_listener->set_name("reverse_conn_listener");
    init_listener->set_stat_prefix("reverse_conn_listener");
    init_listener->mutable_listener_filters_timeout()->set_seconds(0);

    // Use rc:// address format to encode reverse connection metadata.
    // Format: rc://node_id:cluster_id:tenant_id@upstream_cluster_name:connection_count
    auto* init_address = init_listener->mutable_address()->mutable_socket_address();
    init_address->set_address(
        fmt::format("rc://{}:{}:{}@tunnel_cluster:1", node_id, cluster_id, tenant_id));
    init_address->set_port_value(0);
    init_address->set_resolver_name("envoy.resolvers.reverse_connection");

    // Add a simple HTTP connection manager to the initiating listener that routes
    // traffic coming back through the reverse tunnel to the fake upstream.
    auto* init_chain = init_listener->add_filter_chains();
    auto* init_hcm_filter = init_chain->add_filters();
    init_hcm_filter->set_name("envoy.filters.network.http_connection_manager");

    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
        init_hcm;
    init_hcm.set_stat_prefix("reverse_conn_initiator");
    init_hcm.set_codec_type(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::AUTO);

    auto* init_route_config = init_hcm.mutable_route_config();
    init_route_config->set_name("local_route");
    auto* init_virtual_host = init_route_config->add_virtual_hosts();
    init_virtual_host->set_name("backend");
    init_virtual_host->add_domains("*");

    auto* init_route = init_virtual_host->add_routes();
    init_route->mutable_match()->set_prefix("/");
    init_route->mutable_route()->set_cluster("cluster_0");

    auto* init_router = init_hcm.add_http_filters();
    init_router->set_name("envoy.filters.http.router");
    std::ignore = init_router->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());

    std::ignore = init_hcm_filter->mutable_typed_config()->PackFrom(init_hcm);

    // Create the tunnel cluster that points to the upstream tunnel listener.
    // This cluster is used by the rc:// address to establish reverse tunnel connections.
    auto* tunnel_cluster = bootstrap.mutable_static_resources()->add_clusters();
    tunnel_cluster->set_name("tunnel_cluster");
    tunnel_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    tunnel_cluster->mutable_connect_timeout()->set_seconds(5);
    tunnel_cluster->mutable_load_assignment()->set_cluster_name("tunnel_cluster");

    auto* tunnel_locality = tunnel_cluster->mutable_load_assignment()->add_endpoints();
    auto* tunnel_lb_endpoint = tunnel_locality->add_lb_endpoints();
    auto* tunnel_endpoint = tunnel_lb_endpoint->mutable_endpoint();
    auto* tunnel_addr = tunnel_endpoint->mutable_address()->mutable_socket_address();
    tunnel_addr->set_address(loopback_addr);
    tunnel_addr->set_port_value(tunnel_listener_port);

    // Allow caller to modify tunnel cluster (e.g., add TLS transport socket)
    if (tunnel_cluster_modifier) {
      tunnel_cluster_modifier(tunnel_cluster);
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseConnectionClusterIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// End-to-end reverse connection cluster test where:
// 1. A listener with reverse_tunnel filter accepts reverse tunnel connections.
// 2. A reverse connection cluster initiates connections to that listener.
// 3. HTTP traffic flows through the reverse tunnel to a fake upstream.
TEST_P(ReverseConnectionClusterIntegrationTest, EndToEndReverseTunnelTest) {
  DISABLE_IF_ADMIN_DISABLED; // Test requires admin interface for cleanup.

  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();

  // Configure the full reverse tunnel flow with cluster using helper.
  config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port);
  });

  // Initialize the test server.
  initialize();

  // Register listener ports in the order they were created.
  // First, the tunnel listener, then the egress listener.
  registerTestServerPorts({"tunnel_listener", "egress_listener"});

  ENVOY_LOG_MISC(info, "Waiting for reverse tunnel connections to be established.");

  // Wait for reverse tunnel to establish.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1),
                               std::chrono::milliseconds(5000));
  // Wait for the listener to accept a downstream connection.
  test_server_->waitForCounter("listener.reverse_conn_listener.downstream_cx_total", Ge(1),
                               std::chrono::milliseconds(5000));

  // Verify reverse tunnel stats.
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Ge(1));
  test_server_->waitForGauge("reverse_tunnel_acceptor.clusters.test-cluster-id", Ge(1));

  // Verify no handshake errors occurred.
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.parse_error")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.rejected")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.validation_failed")->value(), 0);

  // Verify downstream initiator stats (with detailed stats enabled).
  ENVOY_LOG_MISC(info, "Verifying downstream reverse tunnel initiator stats.");
  // Wait for initiator connection stats - the stat name includes the actual address:port.
  const std::string formatted_tunnel_address = formattedTunnelAddress(tunnel_listener_port);
  const std::string initiator_host_stat =
      fmt::format("reverse_tunnel_initiator.host.{}.connected", formatted_tunnel_address);
  test_server_->waitForGauge(initiator_host_stat, Ge(1), std::chrono::milliseconds(2000));

  // Verify cluster-level initiator stats.
  test_server_->waitForGauge("reverse_tunnel_initiator.cluster.tunnel_cluster.connected", Ge(1));

  ENVOY_LOG_MISC(info, "Reverse tunnel established. Sending HTTP request through tunnel.");

  // Now send an HTTP request through the egress listener which routes to the reverse
  // connection cluster.
  codec_client_ = makeHttpConnection(lookupPort("egress_listener"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Wait for the request to arrive at the fake upstream through the reverse tunnel.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Verify the request made it through.
  EXPECT_EQ(upstream_request_->headers().getPathValue(), "/test/long/url");
  EXPECT_EQ(upstream_request_->headers().getMethodValue(), "GET");

  // Send a response with a body back through the tunnel.
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData("reverse-tunnel-body", true);

  // Verify the response and its body made it back to the client over the HTTP/2 tunnel.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("reverse-tunnel-body", response->body());

  ENVOY_LOG_MISC(info, "End-to-end request/response through reverse tunnel successful.");

  // Verify cluster stats for the reverse connection cluster.
  ENVOY_LOG_MISC(info, "Verifying reverse connection cluster stats.");
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_total", Ge(1));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_total", Ge(1));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_completed", Ge(1));
  EXPECT_EQ(
      test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_connect_fail")->value(),
      0);

  // Test concurrent requests with different headers using the established tunnel.
  ENVOY_LOG_MISC(info, "Testing concurrent requests with different headers.");

  // Create multiple concurrent requests using various tunnel identifiers.
  std::vector<IntegrationStreamDecoderPtr> responses;
  std::vector<Http::TestRequestHeaderMapImpl> test_headers;

  // Request 1: Use default node-id (test-node-id via Lua script default).
  test_headers.push_back(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/test/path1"}, {":scheme", "http"}, {":authority", "host"}});

  // Request 2: Explicitly specify x-node-id header with test-node-id.
  test_headers.push_back(Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                                        {":path", "/test/path2"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"x-node-id", "test-node-id"}});

  // Request 3: Use x-cluster-id header with test-cluster-id.
  test_headers.push_back(Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                                        {":path", "/test/path3"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"x-cluster-id", "test-cluster-id"}});

  // Request 4: Both x-node-id and x-cluster-id (x-node-id takes precedence per Lua).
  test_headers.push_back(Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                                        {":path", "/test/path4"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"x-node-id", "test-node-id"},
                                                        {"x-cluster-id", "test-cluster-id"}});

  // Request 5: Another request with default routing to verify tunnel reuse.
  test_headers.push_back(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/test/path5"}, {":scheme", "http"}, {":authority", "host"}});

  // Send all requests concurrently.
  ENVOY_LOG_MISC(info, "Sending {} concurrent requests.", test_headers.size());
  for (size_t i = 0; i < test_headers.size(); i++) {
    auto encoder_decoder = codec_client_->startRequest(test_headers[i]);
    responses.push_back(std::move(encoder_decoder.second));
    codec_client_->sendData(encoder_decoder.first, 0, true);
  }

  // Collect all upstream streams.
  ENVOY_LOG_MISC(info, "Collecting {} upstream streams.", test_headers.size());
  std::vector<FakeStreamPtr> upstream_streams;
  for (size_t i = 0; i < test_headers.size(); i++) {
    FakeStreamPtr stream;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, stream));
    ASSERT_TRUE(stream->waitForEndStream(*dispatcher_));
    upstream_streams.push_back(std::move(stream));
  }

  // Verify all upstream streams received expected paths and respond to all.
  ENVOY_LOG_MISC(info, "Responding to {} upstream streams.", upstream_streams.size());
  for (size_t i = 0; i < upstream_streams.size(); i++) {
    const auto actual_path = upstream_streams[i]->headers().getPathValue();
    ENVOY_LOG_MISC(info, "Upstream stream {} received request with path: {}", i, actual_path);

    // Verify it's one of our expected test paths.
    bool path_matched = false;
    for (size_t j = 1; j <= 5; j++) {
      if (actual_path == fmt::format("/test/path{}", j)) {
        path_matched = true;
        break;
      }
    }
    EXPECT_TRUE(path_matched) << "Unexpected path: " << actual_path;

    // Send response.
    Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    upstream_streams[i]->encodeHeaders(response_headers, true);
  }

  // Wait for all responses to complete.
  ENVOY_LOG_MISC(info, "Waiting for all {} responses to complete.", responses.size());
  for (size_t i = 0; i < responses.size(); i++) {
    ASSERT_TRUE(responses[i]->waitForEndStream());
    EXPECT_TRUE(responses[i]->complete());
    EXPECT_EQ("200", responses[i]->headers().getStatusValue());
  }

  ENVOY_LOG_MISC(info, "All {} concurrent requests successfully completed.", responses.size());

  // Verify updated cluster stats after concurrent requests.
  ENVOY_LOG_MISC(info, "Verifying updated stats after concurrent requests.");
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_total",
                               Ge(6)); // 1 initial + 5 concurrent
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_completed", Ge(6));

  // Verify that all requests routed through the existing reverse tunnel.
  // Since all requests use test-node-id or test-cluster-id (which both map to the same tunnel),
  // they all successfully use the established connection.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(1));
  ENVOY_LOG_MISC(info,
                 "All concurrent requests successfully routed through single established tunnel.");

  ENVOY_LOG_MISC(info, "All tests completed successfully.");

  // Cleanup connections before server shutdown.
  cleanupUpstreamAndDownstream();

  // Drain listeners via admin interface to ensure proper cleanup of reverse connection sockets
  // before workers are destroyed.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());

  // Wait for listeners to be fully stopped before test cleanup.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(3),
                               std::chrono::milliseconds(5000));
}

// End-to-end reverse connection cluster test with mTLS.
TEST_P(ReverseConnectionClusterIntegrationTest, EndToEndReverseTunnelTestWithMutualTLS) {
  DISABLE_IF_ADMIN_DISABLED; // Test requires admin interface for cleanup.

  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();

  const std::string rundir = TestEnvironment::runfilesDirectory();

  // Configure the full reverse tunnel flow with mTLS.
  config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr,
                                    rundir](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Define modifiers for TLS configuration
    auto tunnel_listener_modifier = [&rundir](envoy::config::listener::v3::FilterChain* chain) {
      // Configure downstream TLS context (server side) for tunnel_listener on responder envoy.
      auto* transport_socket = chain->mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");

      envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

      // Server certificates.
      auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
      tls_cert->mutable_certificate_chain()->set_filename(
          rundir + "/test/config/integration/certs/servercert.pem");
      tls_cert->mutable_private_key()->set_filename(rundir +
                                                    "/test/config/integration/certs/serverkey.pem");

      // Require client certificate for mTLS.
      tls_context.mutable_require_client_certificate()->set_value(true);

      // Trusted CA list for validating client certificates.
      tls_context.mutable_common_tls_context()
          ->mutable_validation_context()
          ->mutable_trusted_ca()
          ->set_filename(rundir + "/test/config/integration/certs/cacert.pem");

      tls_context.mutable_common_tls_context()->add_alpn_protocols("http/1.1");

      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    };

    auto tunnel_cluster_modifier = [&rundir](envoy::config::cluster::v3::Cluster* cluster) {
      // Configure upstream TLS context for tunnel_cluster on initiator envoy.
      auto* transport_socket = cluster->mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");

      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;

      // Client certificate for mTLS.
      auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
      tls_cert->mutable_certificate_chain()->set_filename(
          rundir + "/test/config/integration/certs/clientcert.pem");
      tls_cert->mutable_private_key()->set_filename(rundir +
                                                    "/test/config/integration/certs/clientkey.pem");

      // Trusted CA list for validating server certificate.
      tls_context.mutable_common_tls_context()
          ->mutable_validation_context()
          ->mutable_trusted_ca()
          ->set_filename(rundir + "/test/config/integration/certs/cacert.pem");

      tls_context.mutable_common_tls_context()->add_alpn_protocols("http/1.1");

      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    };

    configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port, "test-node-id",
                                "test-cluster-id", "test-tenant-id", tunnel_cluster_modifier,
                                tunnel_listener_modifier);
  });

  // Initialize the test server.
  initialize();

  // Register listener ports in the order they were created.
  registerTestServerPorts({"tunnel_listener", "egress_listener"});

  ENVOY_LOG_MISC(info, "Waiting for mTLS reverse tunnel connections to be established.");

  // Wait for reverse tunnel to establish with mTLS.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1),
                               std::chrono::milliseconds(5000));
  test_server_->waitForCounter("listener.reverse_conn_listener.downstream_cx_total", Ge(1),
                               std::chrono::milliseconds(5000));

  // Verify reverse tunnel stats.
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Ge(1));
  test_server_->waitForGauge("reverse_tunnel_acceptor.clusters.test-cluster-id", Ge(1));

  // Verify no handshake errors occurred.
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.parse_error")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.rejected")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.validation_failed")->value(), 0);

  // Verify downstream initiator stats.
  ENVOY_LOG_MISC(info, "Verifying downstream reverse tunnel initiator stats.");
  const std::string formatted_tunnel_address = formattedTunnelAddress(tunnel_listener_port);
  const std::string initiator_host_stat =
      fmt::format("reverse_tunnel_initiator.host.{}.connected", formatted_tunnel_address);
  test_server_->waitForGauge(initiator_host_stat, Ge(1), std::chrono::milliseconds(1000));
  test_server_->waitForGauge("reverse_tunnel_initiator.cluster.tunnel_cluster.connected", Ge(1));

  // Give a small delay for pings to occur.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1),
                               std::chrono::milliseconds(1000));

  ENVOY_LOG_MISC(info, "Sending HTTP request through mTLS tunnel.");

  // Send an HTTP request through the egress listener which routes to the reverse
  // connection cluster.
  codec_client_ = makeHttpConnection(lookupPort("egress_listener"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Wait for the request to arrive at the fake upstream through the reverse tunnel.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Verify the request made it through.
  EXPECT_EQ(upstream_request_->headers().getPathValue(), "/test/long/url");
  EXPECT_EQ(upstream_request_->headers().getMethodValue(), "GET");

  // Send response back through the tunnel.
  upstream_request_->encodeHeaders(default_response_headers_, true);

  // Verify the response made it back to the client.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  ENVOY_LOG_MISC(info, "End-to-end request/response through mTLS reverse tunnel successful.");

  // Verify cluster stats for the reverse connection cluster.
  ENVOY_LOG_MISC(info, "Verifying reverse connection cluster stats.");
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_total", Ge(1));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_total", Ge(1));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_completed", Ge(1));
  EXPECT_EQ(
      test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_connect_fail")->value(),
      0);

  ENVOY_LOG_MISC(info, "mTLS reverse tunnel test completed successfully.");

  // Cleanup connections before server shutdown.
  cleanupUpstreamAndDownstream();

  // Drain listeners via admin interface to ensure proper cleanup of reverse connection sockets
  // before workers are destroyed.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());

  // Wait for listeners to be fully stopped before test cleanup.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(3),
                               std::chrono::milliseconds(5000));
}

// Runs an application mTLS session over a reverse tunnel across several RPING keepalive cycles.
TEST_P(ReverseConnectionClusterIntegrationTest, MutualTLSSurvivesRpingKeepalive) {
  DISABLE_IF_ADMIN_DISABLED;

  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();
  const std::string rundir = TestEnvironment::runfilesDirectory();

  config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr,
                                    rundir](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto tunnel_listener_modifier = [&rundir](envoy::config::listener::v3::FilterChain* chain) {
      auto* transport_socket = chain->mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");

      envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
      auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
      tls_cert->mutable_certificate_chain()->set_filename(
          rundir + "/test/config/integration/certs/servercert.pem");
      tls_cert->mutable_private_key()->set_filename(rundir +
                                                    "/test/config/integration/certs/serverkey.pem");
      tls_context.mutable_require_client_certificate()->set_value(true);
      tls_context.mutable_common_tls_context()
          ->mutable_validation_context()
          ->mutable_trusted_ca()
          ->set_filename(rundir + "/test/config/integration/certs/cacert.pem");
      tls_context.mutable_common_tls_context()->add_alpn_protocols("http/1.1");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    };

    auto tunnel_cluster_modifier = [&rundir](envoy::config::cluster::v3::Cluster* cluster) {
      auto* transport_socket = cluster->mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");

      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
      auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
      tls_cert->mutable_certificate_chain()->set_filename(
          rundir + "/test/config/integration/certs/clientcert.pem");
      tls_cert->mutable_private_key()->set_filename(rundir +
                                                    "/test/config/integration/certs/clientkey.pem");
      tls_context.mutable_common_tls_context()
          ->mutable_validation_context()
          ->mutable_trusted_ca()
          ->set_filename(rundir + "/test/config/integration/certs/cacert.pem");
      tls_context.mutable_common_tls_context()->add_alpn_protocols("http/1.1");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    };

    // 1s is the smallest ping_interval the test helper takes. The reverse_tunnel filter always
    // detaches the handshake connection after the acceptance response, so the duplicated fd owns
    // the idle tunnel.
    configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port, "test-node-id",
                                "test-cluster-id", "test-tenant-id", tunnel_cluster_modifier,
                                tunnel_listener_modifier, /*add_lua_host_id_filter=*/true,
                                /*ping_interval_seconds=*/1);

    // Layer a fresh application TLS session *through* the established tunnel. The tunnel socket is
    // reused as a raw fd after handoff, so this TLS runs on top of the RPING interceptor: the
    // reverse_connection_cluster (client) and reverse_conn_listener (server) handshake over the
    // reused socket. This drives the interceptor's readv() on the BIO path, where a plaintext
    // RPING keepalive collides with the TLS record stream.
    for (int i = 0; i < bootstrap.mutable_static_resources()->clusters_size(); i++) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(i);
      if (cluster->name() == "reverse_connection_cluster") {
        auto* transport_socket = cluster->mutable_transport_socket();
        transport_socket->set_name("envoy.transport_sockets.tls");
        envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext ctx;
        ctx.mutable_common_tls_context()
            ->mutable_validation_context()
            ->mutable_trusted_ca()
            ->set_filename(rundir + "/test/config/integration/certs/cacert.pem");
        ctx.mutable_common_tls_context()->add_alpn_protocols("h2");
        std::ignore = transport_socket->mutable_typed_config()->PackFrom(ctx);
      }
    }
    for (int i = 0; i < bootstrap.mutable_static_resources()->listeners_size(); i++) {
      auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(i);
      if (listener->name() == "reverse_conn_listener") {
        auto* transport_socket = listener->mutable_filter_chains(0)->mutable_transport_socket();
        transport_socket->set_name("envoy.transport_sockets.tls");
        envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext ctx;
        auto* cert = ctx.mutable_common_tls_context()->add_tls_certificates();
        cert->mutable_certificate_chain()->set_filename(
            rundir + "/test/config/integration/certs/servercert.pem");
        cert->mutable_private_key()->set_filename(rundir +
                                                  "/test/config/integration/certs/serverkey.pem");
        ctx.mutable_common_tls_context()->add_alpn_protocols("h2");
        std::ignore = transport_socket->mutable_typed_config()->PackFrom(ctx);
      }
    }
  });

  initialize();
  registerTestServerPorts({"tunnel_listener", "egress_listener"});

  // Wait for the mTLS reverse tunnel to establish and register in the idle pool.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1),
                               std::chrono::milliseconds(5000));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Ge(1));

  // Hold the tunnel idle across several ping ticks (ping_interval is 1s). Keepalives fire on the
  // idle pooled socket and traverse the live TLS session; the initiator's readv must strip each
  // one. If any leaked into the TLS parser the session would break and the gauge would drop.
  const std::string connected_gauge = "reverse_tunnel_acceptor.nodes.test-node-id";
  for (int tick = 0; tick < 5; tick++) {
    timeSystem().advanceTimeWait(std::chrono::milliseconds(1100));
    // The node is still connected: no RPING corrupted the session into a disconnect.
    EXPECT_GE(test_server_->gauge(connected_gauge)->value(), 1);
  }

  // The tunnel survived the keepalives; a request over the still-live TLS session must succeed.
  codec_client_ = makeHttpConnection(lookupPort("egress_listener"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // No RPING ever corrupted a TLS handshake, and the request completed over the tunnel.
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.parse_error")->value(), 0);
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_completed", Ge(1));

  cleanupUpstreamAndDownstream();

  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
}

// Test resilience when an initiator node goes down and comes back up.
// We use LDS to dynamically remove/add initiator listeners for node-1 while keeping node-2 active.
TEST_P(ReverseConnectionClusterIntegrationTest, ReverseTunnelResiliencyTest) {
  DISABLE_IF_ADMIN_DISABLED;

  const uint32_t cloud1_port = reserveTunnelListenerPort();
  const uint32_t cloud2_port = reserveTunnelListenerPort();
  const std::string loopback_addr =
      GetParam() == Network::Address::IpVersion::v4 ? "127.0.0.1" : "::1";

  // Store listener configs for LDS updates.
  envoy::config::listener::v3::Listener node1_cloud1_config;
  envoy::config::listener::v3::Listener node1_cloud2_config;
  envoy::config::listener::v3::Listener node2_cloud1_config;
  envoy::config::listener::v3::Listener node2_cloud2_config;

  // Configure with LDS for dynamic initiator listener management.
  config_helper_.addConfigModifier([cloud1_port, cloud2_port, loopback_addr, &node1_cloud1_config,
                                    &node1_cloud2_config, &node2_cloud1_config,
                                    &node2_cloud2_config](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()->clear_listeners();

    // Configure LDS for dynamic listener management.
    auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
    lds_cluster->set_name("lds_cluster");
    lds_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    lds_cluster->mutable_connect_timeout()->set_seconds(5);

    envoy::extensions::upstreams::http::v3::HttpProtocolOptions lds_http_options;
    lds_http_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    std::ignore = (*lds_cluster->mutable_typed_extension_protocol_options())
                      ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                          .PackFrom(lds_http_options);

    auto* lds_load_assignment = lds_cluster->mutable_load_assignment();
    lds_load_assignment->set_cluster_name("lds_cluster");
    auto* lds_endpoint = lds_load_assignment->add_endpoints()->add_lb_endpoints();
    lds_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_address(
        loopback_addr);
    lds_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address()->set_port_value(
        0); // Will be set by fake upstream

    // Configure dynamic listener resources via LDS.
    auto* lds_config_source = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
    lds_config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* lds_api_config_source = lds_config_source->mutable_api_config_source();
    lds_api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
    lds_api_config_source->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* grpc_service = lds_api_config_source->add_grpc_services();
    grpc_service->mutable_envoy_grpc()->set_cluster_name("lds_cluster");

    // Helper lambda to build an initiator listener config.
    auto build_initiator_listener = [&](envoy::config::listener::v3::Listener& listener, int node,
                                        int cloud) {
      listener.set_name(fmt::format("node_{}_to_cloud_{}", node, cloud));
      listener.set_stat_prefix("reverse_conn_listener");
      listener.mutable_listener_filters_timeout()->set_seconds(0);
      listener.set_drain_type(envoy::config::listener::v3::Listener::DEFAULT);

      auto* init_address = listener.mutable_address()->mutable_socket_address();
      init_address->set_address(
          fmt::format("rc://node-{}:test-cluster:test-tenant@tunnel_cluster_{}:1", node, cloud));
      init_address->set_port_value(0);
      init_address->set_resolver_name("envoy.resolvers.reverse_connection");

      auto* init_chain = listener.add_filter_chains();
      auto* init_hcm_filter = init_chain->add_filters();
      init_hcm_filter->set_name("envoy.filters.network.http_connection_manager");

      envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
          init_hcm;
      init_hcm.set_stat_prefix(fmt::format("node_{}_to_cloud_{}", node, cloud));
      init_hcm.set_codec_type(envoy::extensions::filters::network::http_connection_manager::v3::
                                  HttpConnectionManager::AUTO);

      auto* init_route_config = init_hcm.mutable_route_config();
      init_route_config->set_name("local_route");
      auto* init_virtual_host = init_route_config->add_virtual_hosts();
      init_virtual_host->set_name("backend");
      init_virtual_host->add_domains("*");

      auto* init_route = init_virtual_host->add_routes();
      init_route->mutable_match()->set_prefix("/");
      init_route->mutable_route()->set_cluster("cluster_0");

      auto* init_router = init_hcm.add_http_filters();
      init_router->set_name("envoy.filters.http.router");
      std::ignore = init_router->mutable_typed_config()->PackFrom(
          envoy::extensions::filters::http::router::v3::Router());

      std::ignore = init_hcm_filter->mutable_typed_config()->PackFrom(init_hcm);
    };

    // Build initiator listener configs.
    build_initiator_listener(node1_cloud1_config, 1, 1);
    build_initiator_listener(node1_cloud2_config, 1, 2);
    build_initiator_listener(node2_cloud1_config, 2, 1);
    build_initiator_listener(node2_cloud2_config, 2, 2);

    // Create static cloud acceptor listeners.
    for (int i = 1; i <= 2; i++) {
      auto* cloud_listener = bootstrap.mutable_static_resources()->add_listeners();
      cloud_listener->set_name(fmt::format("cloud_{}_listener", i));
      cloud_listener->mutable_address()->mutable_socket_address()->set_address(loopback_addr);
      cloud_listener->mutable_address()->mutable_socket_address()->set_port_value(
          i == 1 ? cloud1_port : cloud2_port);

      auto* cloud_chain = cloud_listener->add_filter_chains();
      auto* rt_filter = cloud_chain->add_filters();
      rt_filter->set_name("envoy.filters.network.reverse_tunnel");

      envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
      rt_config.mutable_ping_interval()->set_seconds(60);
      rt_config.set_request_path("/reverse_connections/request");
      rt_config.set_request_method(envoy::config::core::v3::GET);
      std::ignore = rt_filter->mutable_typed_config()->PackFrom(rt_config);
    }

    // Create static egress listener.
    auto* egress_listener = bootstrap.mutable_static_resources()->add_listeners();
    egress_listener->set_name("egress_listener");
    auto* egress_address = egress_listener->mutable_address()->mutable_socket_address();
    egress_address->set_address(loopback_addr);
    egress_address->set_port_value(0);

    auto* egress_chain = egress_listener->add_filter_chains();
    auto* egress_hcm_filter = egress_chain->add_filters();
    egress_hcm_filter->set_name("envoy.filters.network.http_connection_manager");

    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager
        egress_hcm;
    egress_hcm.set_stat_prefix("egress_http");
    egress_hcm.set_codec_type(envoy::extensions::filters::network::http_connection_manager::v3::
                                  HttpConnectionManager::AUTO);

    auto* egress_route_config = egress_hcm.mutable_route_config();
    egress_route_config->set_name("local_route");
    auto* egress_virtual_host = egress_route_config->add_virtual_hosts();
    egress_virtual_host->set_name("backend");
    egress_virtual_host->add_domains("*");

    auto* egress_route = egress_virtual_host->add_routes();
    egress_route->mutable_match()->set_prefix("/");
    egress_route->mutable_route()->set_cluster("reverse_connection_cluster");

    // Retry transient reverse tunnel checkout failures so data requests are deterministic while a
    // freshly reconnected tunnel is still being registered.
    auto* retry_policy = egress_route->mutable_route()->mutable_retry_policy();
    retry_policy->set_retry_on("5xx,reset,connect-failure,refused-stream");
    retry_policy->mutable_num_retries()->set_value(3);

    // Add Lua filter for host ID computation.
    auto* lua_filter = egress_hcm.add_http_filters();
    lua_filter->set_name("envoy.filters.http.lua");
    envoy::extensions::filters::http::lua::v3::Lua lua_config;
    lua_config.mutable_default_source_code()->set_inline_string(R"(
          function envoy_on_request(request_handle)
            local headers = request_handle:headers()
            local node_id = headers:get("x-node-id")
            local cluster_id = headers:get("x-cluster-id")
            local host_id = node_id or cluster_id or "node-1"
            headers:add("x-computed-host-id", host_id)
          end
        )");
    std::ignore = lua_filter->mutable_typed_config()->PackFrom(lua_config);

    auto* egress_router = egress_hcm.add_http_filters();
    egress_router->set_name("envoy.filters.http.router");
    std::ignore = egress_router->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());

    std::ignore = egress_hcm_filter->mutable_typed_config()->PackFrom(egress_hcm);

    // Create reverse connection cluster.
    auto* rc_cluster = bootstrap.mutable_static_resources()->add_clusters();
    rc_cluster->set_name("reverse_connection_cluster");
    rc_cluster->set_lb_policy(envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED);
    rc_cluster->mutable_connect_timeout()->set_seconds(5);

    auto* cluster_type = rc_cluster->mutable_cluster_type();
    cluster_type->set_name("envoy.clusters.reverse_connection");

    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig rc_config;
    rc_config.set_host_id_format("%REQ(x-computed-host-id)%");
    rc_config.mutable_cleanup_interval()->set_seconds(60);
    std::ignore = cluster_type->mutable_typed_config()->PackFrom(rc_config);

    envoy::extensions::upstreams::http::v3::HttpProtocolOptions http_options;
    http_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    std::ignore = (*rc_cluster->mutable_typed_extension_protocol_options())
                      ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                          .PackFrom(http_options);

    // Create 2 tunnel clusters pointing to the 2 cloud listeners.
    for (int i = 1; i <= 2; i++) {
      auto* tunnel_cluster = bootstrap.mutable_static_resources()->add_clusters();
      tunnel_cluster->set_name(fmt::format("tunnel_cluster_{}", i));
      tunnel_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
      tunnel_cluster->mutable_connect_timeout()->set_seconds(5);
      tunnel_cluster->mutable_load_assignment()->set_cluster_name(
          fmt::format("tunnel_cluster_{}", i));

      auto* tunnel_locality = tunnel_cluster->mutable_load_assignment()->add_endpoints();
      auto* tunnel_lb_endpoint = tunnel_locality->add_lb_endpoints();
      auto* tunnel_endpoint = tunnel_lb_endpoint->mutable_endpoint();
      auto* tunnel_addr = tunnel_endpoint->mutable_address()->mutable_socket_address();
      tunnel_addr->set_address(loopback_addr);
      tunnel_addr->set_port_value(i == 1 ? cloud1_port : cloud2_port);
    }
  });

  // Setup for LDS test.
  use_lds_ = false;
  setUpstreamCount(2); // cluster_0 + lds_cluster
  setUpstreamProtocol(Http::CodecType::HTTP2);

  config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.upstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.upstream_socket_interface.v3.UpstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
)EOF");

  config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.downstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
)EOF");

  on_server_init_function_ = [this, &node1_cloud1_config, &node1_cloud2_config,
                              &node2_cloud1_config, &node2_cloud2_config]() {
    createLdsStream();
    ENVOY_LOG_MISC(info, "Sending initial LDS with all 4 initiator listeners.");
    sendLdsResponse(
        {node1_cloud1_config, node1_cloud2_config, node2_cloud1_config, node2_cloud2_config}, "1");
  };

  setDrainTime(std::chrono::seconds(3));

  HttpIntegrationTest::initialize();

  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(1));
  test_server_->waitForCounter("listener_manager.listener_create_success",
                               Ge(4)); // 4 initiator listeners
  test_server_->waitUntilListenersReady();
  test_server_->waitForGauge("listener_manager.total_listeners_active",
                             Ge(7)); // egress + 2 clouds + 4 initiators

  // Register static listener ports (cloud listeners and egress).
  registerTestServerPorts({"cloud_1_listener", "cloud_2_listener", "egress_listener"});

  ENVOY_LOG_MISC(info, "Waiting for all 4 tunnel connections to establish.");

  // Wait for all 4 tunnels (2 nodes x 2 clouds).
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(4),
                               std::chrono::milliseconds(10000));
  test_server_->waitForCounter("listener.reverse_conn_listener.downstream_cx_total", Ge(4),
                               std::chrono::milliseconds(5000));

  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-1", Ge(2));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-2", Ge(2));
  test_server_->waitForGauge("reverse_tunnel_acceptor.clusters.test-cluster", Ge(4));

  ENVOY_LOG_MISC(info, "All 4 tunnels established. Testing initial connectivity.");

  // Send requests through both nodes to verify initial connectivity.
  codec_client_ = makeHttpConnection(lookupPort("egress_listener"));

  Http::TestRequestHeaderMapImpl node1_headers{{":method", "GET"},
                                               {":path", "/node1-test"},
                                               {":scheme", "http"},
                                               {":authority", "host"},
                                               {"x-node-id", "node-1"}};
  auto response1 = codec_client_->makeHeaderOnlyRequest(node1_headers);

  // Wait for the HTTP/2 connection to establish.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  Http::TestRequestHeaderMapImpl node2_headers{{":method", "GET"},
                                               {":path", "/node2-test"},
                                               {":scheme", "http"},
                                               {":authority", "host"},
                                               {"x-node-id", "node-2"}};
  auto response2 = codec_client_->makeHeaderOnlyRequest(node2_headers);

  // Reuse the same HTTP/2 connection for the second stream.
  FakeStreamPtr upstream_request2;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request2));
  ASSERT_TRUE(upstream_request2->waitForEndStream(*dispatcher_));
  upstream_request2->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  ENVOY_LOG_MISC(info, "Initial connectivity verified for both nodes.");

  // Simulate node-1 going down by removing its initiator listeners via LDS.
  ENVOY_LOG_MISC(info, "Simulating node-1 failure by removing its initiator listeners via LDS.");
  sendLdsResponse({node2_cloud1_config, node2_cloud2_config}, "2");

  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(2));
  test_server_->waitForCounter("listener_manager.listener_removed",
                               Ge(2)); // 2 node-1 listeners removed

  // Verify stats show reduced connections (should drop from 4 to 2).
  ENVOY_LOG_MISC(info, "Verifying that node-1 connections are gone.");
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-1", Eq(0));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-2", Eq(2));

  // Verify node-2 still works.
  ENVOY_LOG_MISC(info, "Verifying node-2 still works after node-1 failure.");
  Http::TestRequestHeaderMapImpl node2_verify_headers{{":method", "GET"},
                                                      {":path", "/node2-verify"},
                                                      {":scheme", "http"},
                                                      {":authority", "host"},
                                                      {"x-node-id", "node-2"}};
  auto response3 = codec_client_->makeHeaderOnlyRequest(node2_verify_headers);

  FakeStreamPtr upstream_request3;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request3));
  ASSERT_TRUE(upstream_request3->waitForEndStream(*dispatcher_));
  upstream_request3->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ("200", response3->headers().getStatusValue());

  // Verify node-1 requests fail (no available connection).
  ENVOY_LOG_MISC(info, "Verifying node-1 requests fail.");
  Http::TestRequestHeaderMapImpl node1_fail_headers{{":method", "GET"},
                                                    {":path", "/node1-fail"},
                                                    {":scheme", "http"},
                                                    {":authority", "host"},
                                                    {"x-node-id", "node-1"}};
  auto response4 = codec_client_->makeHeaderOnlyRequest(node1_fail_headers);
  ASSERT_TRUE(response4->waitForEndStream());
  EXPECT_EQ("503", response4->headers().getStatusValue()); // Service Unavailable

  ENVOY_LOG_MISC(info, "Node-1 failure verified.");

  // Re-add node-1 initiator listeners via LDS to simulate node recovery.
  ENVOY_LOG_MISC(info, "Simulating node-1 recovery by re-adding its initiator listeners via LDS.");
  sendLdsResponse(
      {node1_cloud1_config, node1_cloud2_config, node2_cloud1_config, node2_cloud2_config}, "3");

  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(3));
  test_server_->waitForCounter("listener_manager.listener_create_success",
                               Ge(6)); // 4 initial + 2 re-added

  // Wait for node-1 tunnels to re-establish.
  ENVOY_LOG_MISC(info, "Waiting for node-1 tunnels to re-establish.");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(6),
                               std::chrono::milliseconds(10000)); // 4 initial + 2 reconnect
  test_server_->waitForCounter("listener.reverse_conn_listener.downstream_cx_total", Ge(6),
                               std::chrono::milliseconds(5000));

  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-1", Ge(2));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.node-2", Eq(2));

  // Verify both nodes work after recovery.
  ENVOY_LOG_MISC(info, "Verifying full connectivity restored.");
  Http::TestRequestHeaderMapImpl node1_recovery_headers{{":method", "GET"},
                                                        {":path", "/node1-recovery"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"x-node-id", "node-1"}};
  auto response5 = codec_client_->makeHeaderOnlyRequest(node1_recovery_headers);

  FakeStreamPtr upstream_request5;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request5));
  ASSERT_TRUE(upstream_request5->waitForEndStream(*dispatcher_));
  upstream_request5->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response5->waitForEndStream());
  EXPECT_EQ("200", response5->headers().getStatusValue());

  Http::TestRequestHeaderMapImpl node2_final_headers{{":method", "GET"},
                                                     {":path", "/node2-final"},
                                                     {":scheme", "http"},
                                                     {":authority", "host"},
                                                     {"x-node-id", "node-2"}};
  auto response6 = codec_client_->makeHeaderOnlyRequest(node2_final_headers);

  FakeStreamPtr upstream_request6;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request6));
  ASSERT_TRUE(upstream_request6->waitForEndStream(*dispatcher_));
  upstream_request6->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response6->waitForEndStream());
  EXPECT_EQ("200", response6->headers().getStatusValue());

  ENVOY_LOG_MISC(info, "Initiator resilience test completed successfully!");

  // Cleanup LDS connection first to prevent race with FakeStream destruction.
  cleanupLdsConnection();

  // Cleanup connections before server shutdown.
  cleanupUpstreamAndDownstream();

  // Drain listeners via admin interface to ensure proper cleanup of reverse connection sockets
  // before workers are destroyed.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());

  // Wait for listeners to be fully stopped before test cleanup.
  test_server_->waitForCounter("listener_manager.listener_stopped", Ge(7),
                               std::chrono::milliseconds(5000));
}

// Multi-worker reverse tunnel test where:
// 1. Envoy is configured with 4 workers (concurrency = 4).
// 2. Each worker initiates a reverse tunnel connection to the upstream tunnel listener.
// 3. Stats verify that 4 total nodes are connected and properly distributed across workers.
TEST_P(ReverseConnectionClusterIntegrationTest, MultiWorkerEndToEndReverseTunnelTest) {
  DISABLE_IF_ADMIN_DISABLED; // Test requires admin interface for stats.

  // Set concurrency to 4 to create 4 workers.
  concurrency_ = 4;

  // Use an autonomous upstream that automatically responds with 200 to all requests.
  // transparently.
  autonomous_upstream_ = true;

  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();

  // Configure the reverse tunnel setup. Each worker will initiate its own connection.
  config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port, "test-node-id",
                                "test-cluster-id", "test-tenant-id", nullptr, nullptr,
                                false /* add_lua_host_id_filter */);
  });

  // Initialize the test server with 4 workers.
  initialize();

  // Register listener ports.
  registerTestServerPorts({"tunnel_listener", "egress_listener"});

  ENVOY_LOG_MISC(info, "Waiting for all 4 workers to establish reverse tunnel connections.");

  // Each of the 4 workers should establish 1 connection, so we expect 4 total handshakes.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(4),
                               std::chrono::milliseconds(10000));
  test_server_->waitForCounter("listener.reverse_conn_listener.downstream_cx_total", Ge(4),
                               std::chrono::milliseconds(5000));

  // Verify total node connections. Since all workers use the same node-id (test-node-id),
  // the acceptor should show 4 connections from the same logical node.
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Ge(4));
  test_server_->waitForGauge("reverse_tunnel_acceptor.clusters.test-cluster-id", Ge(4));

  // Verify no handshake errors occurred.
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.parse_error")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.rejected")->value(), 0);
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.validation_failed")->value(), 0);

  ENVOY_LOG_MISC(
      info, "All 4 worker tunnels established. Verifying per-worker reverse connection stats.");

  // Verify that each worker initiated exactly 1 connection (initiator side).
  ENVOY_LOG_MISC(info, "Verifying per-worker initiator connections.");
  const std::string formatted_tunnel_address = formattedTunnelAddress(tunnel_listener_port);

  for (int worker_id = 0; worker_id < 4; worker_id++) {
    // Check per-worker host stat (connected to tunnel_cluster)
    const std::string worker_host_stat =
        fmt::format("reverse_tunnel_initiator.worker_{}.host.{}.connected", worker_id,
                    formatted_tunnel_address);
    test_server_->waitForGauge(worker_host_stat, Eq(1), std::chrono::milliseconds(2000));

    // Check per-worker cluster stat
    const std::string worker_cluster_stat = fmt::format(
        "reverse_tunnel_initiator.worker_{}.cluster.tunnel_cluster.connected", worker_id);
    test_server_->waitForGauge(worker_cluster_stat, Eq(1), std::chrono::milliseconds(2000));

    ENVOY_LOG_MISC(info, "Worker {} has initiated 1 reverse connection.", worker_id);
  }

  // Verify cross-worker initiator stats (aggregated across all workers).
  const std::string cross_worker_initiator_host_stat =
      fmt::format("reverse_tunnel_initiator.host.{}.connected", formatted_tunnel_address);
  test_server_->waitForGauge(cross_worker_initiator_host_stat, Eq(4),
                             std::chrono::milliseconds(2000));
  const std::string cross_worker_initiator_cluster_stat =
      "reverse_tunnel_initiator.cluster.tunnel_cluster.connected";
  test_server_->waitForGauge(cross_worker_initiator_cluster_stat, Eq(4),
                             std::chrono::milliseconds(2000));

  // Verify that each worker accepted exactly 1 connection (acceptor side).
  ENVOY_LOG_MISC(info, "Verifying per-worker acceptor connections.");

  for (int worker_id = 0; worker_id < 4; worker_id++) {
    // Check per-worker node stat
    const std::string worker_node_stat =
        fmt::format("reverse_tunnel_acceptor.worker_{}.node.test-node-id", worker_id);
    test_server_->waitForGauge(worker_node_stat, Eq(1), std::chrono::milliseconds(2000));

    // Check per-worker cluster stat
    const std::string worker_cluster_stat =
        fmt::format("reverse_tunnel_acceptor.worker_{}.cluster.test-cluster-id", worker_id);
    test_server_->waitForGauge(worker_cluster_stat, Eq(1), std::chrono::milliseconds(2000));

    // No request has taken a tunnel yet, so each worker holds its one tunnel idle.
    const std::string worker_idle_stat =
        fmt::format("reverse_tunnel_acceptor.worker_{}.idle.cluster.test-cluster-id", worker_id);
    test_server_->waitForGauge(worker_idle_stat, Eq(1), std::chrono::milliseconds(2000));

    // Check per-worker aggregate metrics (total_nodes and total_clusters for each worker)
    const std::string worker_total_nodes_stat =
        fmt::format("reverse_tunnel_acceptor.worker_{}.total_nodes", worker_id);
    test_server_->waitForGauge(worker_total_nodes_stat, Eq(1), std::chrono::milliseconds(2000));

    const std::string worker_total_clusters_stat =
        fmt::format("reverse_tunnel_acceptor.worker_{}.total_clusters", worker_id);
    test_server_->waitForGauge(worker_total_clusters_stat, Eq(1), std::chrono::milliseconds(2000));

    ENVOY_LOG_MISC(info, "Worker {} has accepted 1 reverse connection.", worker_id);
  }

  // Allow a short post-handshake stabilization window before issuing data requests.
  // This exercises the contract that data is not sent during handshake completion.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(2000));

  ENVOY_LOG_MISC(info, "Sending requests across one downstream connection per worker.");

  // Open one downstream connection per worker and send several requests on each, so every worker's
  // tunnel is exercised on the data path. The egress route retry policy absorbs any transient
  // reverse tunnel checkout failure, so every request must return 200.
  constexpr int num_connections = 4;
  constexpr int requests_per_connection = 3;
  const int num_requests = num_connections * requests_per_connection;

  std::vector<IntegrationCodecClientPtr> codec_clients;
  std::vector<IntegrationStreamDecoderPtr> responses;
  for (int conn = 0; conn < num_connections; conn++) {
    codec_clients.push_back(makeHttpConnection(lookupPort("egress_listener")));
    for (int req = 0; req < requests_per_connection; req++) {
      Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                             {":path", fmt::format("/test/path{}-{}", conn, req)},
                                             {":scheme", "http"},
                                             {":authority", "host"},
                                             {"x-computed-host-id", "test-node-id"}};
      auto encoder_decoder = codec_clients.back()->startRequest(headers);
      responses.push_back(std::move(encoder_decoder.second));
      codec_clients.back()->sendData(encoder_decoder.first, 0, true);
    }
  }

  // Every request must complete with 200.
  for (auto& response : responses) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Verify cluster stats: all requests were served through the tunnel.
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_total",
                               Ge(num_requests));

  // Verify that the 4 worker tunnels were established.
  EXPECT_EQ(test_server_->counter("reverse_tunnel.handshake.accepted")->value(), 4);

  ENVOY_LOG_MISC(info, "Multi-worker reverse tunnel test completed successfully!");

  // Close the downstream client connections.
  for (auto& client : codec_clients) {
    client->close();
  }

  // Drain listeners via admin interface to ensure proper cleanup of reverse connection sockets
  // before workers are destroyed.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());

  // Wait for listeners to be fully stopped before test cleanup.
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(3),
                               std::chrono::milliseconds(5000));
}

// An rc:// initiator listener whose per-host connection count is outside the supported [0, 1024]
// range is cleanly rejected when it arrives over LDS.
TEST_P(ReverseConnectionClusterIntegrationTest, OutOfRangeReverseConnectionListenerRejectedViaLds) {
  const std::string loopback_addr = loopbackAddress();

  // Serve dynamic listeners over LDS from a static gRPC cluster. With no static listeners the
  // server comes up purely from LDS, so the rejected update is observed in isolation.
  config_helper_.addConfigModifier(
      [loopback_addr](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        bootstrap.mutable_static_resources()->clear_listeners();

        auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
        lds_cluster->set_name("lds_cluster");
        lds_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
        lds_cluster->mutable_connect_timeout()->set_seconds(5);

        envoy::extensions::upstreams::http::v3::HttpProtocolOptions lds_http_options;
        lds_http_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
        std::ignore = (*lds_cluster->mutable_typed_extension_protocol_options())
                          ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                              .PackFrom(lds_http_options);

        auto* lds_endpoint =
            lds_cluster->mutable_load_assignment()->add_endpoints()->add_lb_endpoints();
        lds_cluster->mutable_load_assignment()->set_cluster_name("lds_cluster");
        auto* lds_address =
            lds_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
        lds_address->set_address(loopback_addr);
        lds_address->set_port_value(0); // Filled in by the fake upstream.

        auto* lds_config = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
        lds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
        auto* lds_api = lds_config->mutable_api_config_source();
        lds_api->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
        lds_api->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
        lds_api->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name("lds_cluster");
      });

  use_lds_ = false;
  setUpstreamCount(2); // cluster_0 + lds_cluster.
  setUpstreamProtocol(Http::CodecType::HTTP2);

  on_server_init_function_ = [this]() {
    createLdsStream();

    envoy::service::discovery::v3::DiscoveryRequest initial_request;
    ASSERT_TRUE(lds_upstream_info_.stream_->waitForGrpcMessage(*dispatcher_, initial_request));
    EXPECT_FALSE(initial_request.has_error_detail());

    envoy::config::listener::v3::Listener listener;
    listener.set_name("out_of_range_reverse_conn_listener");
    listener.set_stat_prefix("out_of_range_reverse_conn_listener");

    // A per-host connection count of 1025 is above the supported range, so the resolver rejects
    // the address and listener creation fails.
    auto* address = listener.mutable_address()->mutable_socket_address();
    address->set_address("rc://node:cluster:tenant@remote_cluster:1025");
    address->set_port_value(0);
    address->set_resolver_name("envoy.resolvers.reverse_connection");

    auto* hcm_filter = listener.add_filter_chains()->add_filters();
    hcm_filter->set_name("envoy.filters.network.http_connection_manager");
    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
    hcm.set_stat_prefix("out_of_range");
    auto* virtual_host = hcm.mutable_route_config()->add_virtual_hosts();
    virtual_host->set_name("backend");
    virtual_host->add_domains("*");
    auto* route = virtual_host->add_routes();
    route->mutable_match()->set_prefix("/");
    route->mutable_route()->set_cluster("cluster_0");
    hcm.add_http_filters()->set_name("envoy.filters.http.router");
    std::ignore = hcm.mutable_http_filters(0)->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());
    std::ignore = hcm_filter->mutable_typed_config()->PackFrom(hcm);

    sendLdsResponse({listener}, "1");
  };

  // Assert on the resolver's specific error so the test cannot pass on an unrelated rejection.
  EXPECT_LOG_CONTAINS("warning", "outside the supported range", {
    HttpIntegrationTest::initialize();
    test_server_->waitForCounter("listener_manager.lds.update_rejected", Ge(1));
  });

  // Consume and assert the NACK sent by Envoy in response to the rejected listener config.
  envoy::service::discovery::v3::DiscoveryRequest nack;
  ASSERT_TRUE(lds_upstream_info_.stream_->waitForGrpcMessage(*dispatcher_, nack));
  EXPECT_TRUE(nack.has_error_detail());
  EXPECT_THAT(nack.error_detail().message(), HasSubstr("outside the supported range"));

  cleanupLdsConnection();
}

// An rc:// initiator listener with a per-host connection count of 0 loads over LDS and dials
// nothing. Raising the count over LDS replaces the listener, which then dials, and lowering it back
// to 0 drains the tunnel without redialing.
TEST_P(ReverseConnectionClusterIntegrationTest, ZeroCountReverseConnectionListenerUpdatedViaLds) {
  DISABLE_IF_ADMIN_DISABLED; // Test requires admin interface for cleanup.

  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();

  config_helper_.addConfigModifier([tunnel_listener_port, loopback_addr](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()->clear_listeners();

    // Serve the initiator listener over LDS from a static gRPC cluster.
    auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
    lds_cluster->set_name("lds_cluster");
    lds_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    lds_cluster->mutable_connect_timeout()->set_seconds(5);
    envoy::extensions::upstreams::http::v3::HttpProtocolOptions lds_http_options;
    lds_http_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    std::ignore = (*lds_cluster->mutable_typed_extension_protocol_options())
                      ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                          .PackFrom(lds_http_options);
    lds_cluster->mutable_load_assignment()->set_cluster_name("lds_cluster");
    auto* lds_address = lds_cluster->mutable_load_assignment()
                            ->add_endpoints()
                            ->add_lb_endpoints()
                            ->mutable_endpoint()
                            ->mutable_address()
                            ->mutable_socket_address();
    lds_address->set_address(loopback_addr);
    lds_address->set_port_value(0); // Filled in by the fake upstream.

    auto* lds_config = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
    lds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* lds_api = lds_config->mutable_api_config_source();
    lds_api->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
    lds_api->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    lds_api->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name("lds_cluster");

    // Responder listener whose downstream_cx_total counts every connection the initiator opens.
    auto* tunnel_listener = bootstrap.mutable_static_resources()->add_listeners();
    tunnel_listener->set_name("tunnel_listener");
    tunnel_listener->set_stat_prefix("tunnel_listener");
    auto* tunnel_listener_address = tunnel_listener->mutable_address()->mutable_socket_address();
    tunnel_listener_address->set_address(loopback_addr);
    tunnel_listener_address->set_port_value(tunnel_listener_port);
    auto* rt_filter = tunnel_listener->add_filter_chains()->add_filters();
    rt_filter->set_name("envoy.filters.network.reverse_tunnel");
    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
    rt_config.mutable_ping_interval()->set_seconds(60);
    rt_config.set_request_path("/reverse_connections/request");
    rt_config.set_request_method(envoy::config::core::v3::GET);
    std::ignore = rt_filter->mutable_typed_config()->PackFrom(rt_config);

    // Remote cluster that the initiator listener dials.
    auto* tunnel_cluster = bootstrap.mutable_static_resources()->add_clusters();
    tunnel_cluster->set_name("tunnel_cluster");
    tunnel_cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    tunnel_cluster->mutable_connect_timeout()->set_seconds(5);
    tunnel_cluster->mutable_load_assignment()->set_cluster_name("tunnel_cluster");
    auto* tunnel_cluster_address = tunnel_cluster->mutable_load_assignment()
                                       ->add_endpoints()
                                       ->add_lb_endpoints()
                                       ->mutable_endpoint()
                                       ->mutable_address()
                                       ->mutable_socket_address();
    tunnel_cluster_address->set_address(loopback_addr);
    tunnel_cluster_address->set_port_value(tunnel_listener_port);
  });

  // Only the per-host connection count changes between LDS versions.
  auto initiator_listener = [](uint32_t connection_count) {
    envoy::config::listener::v3::Listener listener;
    listener.set_name("reverse_conn_listener");
    listener.set_stat_prefix("reverse_conn_listener");
    listener.mutable_listener_filters_timeout()->set_seconds(0);
    auto* address = listener.mutable_address()->mutable_socket_address();
    address->set_address(
        fmt::format("rc://node:cluster:tenant@tunnel_cluster:{}", connection_count));
    address->set_port_value(0);
    address->set_resolver_name("envoy.resolvers.reverse_connection");

    auto* hcm_filter = listener.add_filter_chains()->add_filters();
    hcm_filter->set_name("envoy.filters.network.http_connection_manager");
    envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager hcm;
    hcm.set_stat_prefix("reverse_conn_initiator");
    auto* virtual_host = hcm.mutable_route_config()->add_virtual_hosts();
    virtual_host->set_name("backend");
    virtual_host->add_domains("*");
    auto* route = virtual_host->add_routes();
    route->mutable_match()->set_prefix("/");
    route->mutable_route()->set_cluster("cluster_0");
    hcm.add_http_filters()->set_name("envoy.filters.http.router");
    std::ignore = hcm.mutable_http_filters(0)->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::router::v3::Router());
    std::ignore = hcm_filter->mutable_typed_config()->PackFrom(hcm);
    return listener;
  };

  use_lds_ = false;
  setUpstreamCount(2); // cluster_0 + lds_cluster.
  setUpstreamProtocol(Http::CodecType::HTTP2);
  setDrainTime(std::chrono::seconds(3));

  config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.upstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.upstream_socket_interface.v3.UpstreamReverseConnectionSocketInterface
)EOF");
  // Re-check every 100ms, the minimum, so the idle phases span several maintenance ticks.
  config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.downstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface
  maintain_interval: 0.1s
)EOF");

  on_server_init_function_ = [this, &initiator_listener]() {
    createLdsStream();
    sendLdsResponse({initiator_listener(0)}, "1");
  };

  // The count 0 listener loads and its maintenance loop runs, but nothing reaches the responder.
  EXPECT_LOG_CONTAINS("debug", "tunnel_cluster with 0 requested connections per host", {
    HttpIntegrationTest::initialize();
    test_server_->waitForCounter("listener_manager.lds.update_success", Ge(1));
    test_server_->waitUntilListenersReady();
    timeSystem().advanceTimeWait(std::chrono::milliseconds(1000));
  });
  EXPECT_EQ(0, test_server_->counter("listener.tunnel_listener.downstream_cx_total")->value());

  // Raising the count changes the listener address, so the update replaces the listener and the
  // replacement dials.
  sendLdsResponse({initiator_listener(1)}, "2");
  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(2));
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1),
                               std::chrono::milliseconds(5000));
  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Eq(1));

  // Lowering the count back to 0 drains the tunnel, and the replacement's maintenance ticks keep
  // running without redialing.
  sendLdsResponse({initiator_listener(0)}, "3");
  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(3));
  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Eq(0),
                             std::chrono::milliseconds(15000));
  EXPECT_LOG_CONTAINS("debug", "tunnel_cluster with 0 requested connections per host",
                      timeSystem().advanceTimeWait(std::chrono::milliseconds(1000)));
  EXPECT_EQ(1, test_server_->counter("listener.tunnel_listener.downstream_cx_total")->value());
  EXPECT_EQ(1, test_server_->counter("reverse_tunnel.handshake.accepted")->value());

  cleanupLdsConnection();

  // Drain listeners via admin interface to ensure proper cleanup of reverse connection sockets
  // before workers are destroyed.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(drain_response->complete());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(2),
                               std::chrono::milliseconds(5000));
}

// An admin cluster drain reaches a pooled HTTP/2 tunnel's drain-aware codec. This is the control
// for ReverseConnectionClusterHttp1IntegrationTest.DrainSignalingSkipsHttp1Tunnels.
TEST_P(ReverseConnectionClusterIntegrationTest, AdminClusterDrainStartsHttp2TunnelDrain) {
  DISABLE_IF_ADMIN_DISABLED;
  const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
  const std::string loopback_addr = loopbackAddress();
  config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port);
    for (auto& cluster : *bootstrap.mutable_static_resources()->mutable_clusters()) {
      if (cluster.name() != "reverse_connection_cluster") {
        continue;
      }
      envoy::extensions::upstreams::http::reverse_tunnel::v3::ReverseTunnelUpstreamCodecOptions
          codec_options;
      codec_options.set_enable_drain_with_goaway(true);
      std::ignore = (*cluster.mutable_typed_extension_protocol_options())
                        ["envoy.extensions.upstreams.http.reverse_tunnel.v3."
                         "ReverseTunnelUpstreamCodecOptions"]
                            .PackFrom(codec_options);
    }
  });
  initialize();
  registerTestServerPorts({"tunnel_listener", "egress_listener"});
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(1),
                               std::chrono::milliseconds(5000));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Eq(1));
  codec_client_ = makeHttpConnection(lookupPort("egress_listener"));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(
      1,
      test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_http2_total")->value());
  EXPECT_EQ(0, test_server_->counter("reverse_tunnel_upstream_codec.drain_started")->value());

  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/reverse_tunnel/drain_clusters", "", Http::CodecType::HTTP1,
      GetParam());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
  test_server_->waitForCounter("reverse_tunnel_upstream_codec.drain_started", Eq(1));

  cleanupUpstreamAndDownstream();
  drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(3),
                               std::chrono::milliseconds(5000));
}

// Runs the reverse connection cluster over HTTP/1.1. The initiator's HCM detects the protocol from
// the first bytes, so only the responder's cluster changes. A tunnel then carries one request at a
// time, so a request needs an idle pooled connection or a parked tunnel on its worker.
class ReverseConnectionClusterHttp1IntegrationTest
    : public ReverseConnectionClusterIntegrationTest {
protected:
  using HttpConnectionManager =
      envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager;

  struct Http1TunnelConfig {
    // Tunnels each initiator worker keeps open to the responder.
    uint32_t connection_count = 1;
    // Whether the egress route keeps the retry policy the shared setup gives it.
    bool retry_on_failure = true;
    uint32_t ping_interval_seconds = 60;
    // When nonzero, the initiator answers this many requests on a tunnel, the last one with
    // Connection: close, and then closes it.
    uint32_t initiator_max_requests_per_tunnel = 0;
    // When set, the responder writes each lifecycle event name to this file, one per line.
    std::string lifecycle_log_path;
    // Attaches the drain-aware upstream codec options with drain signaling on.
    bool drain_aware_codec = false;
    // When nonzero, the egress route retries only connect failures, this many times, with a backoff
    // long enough that the retries outlast a request the case holds open.
    uint32_t connect_failure_retries = 0;
    // Wraps the initiator's HCM in the drain-aware HCM with enable_drain_with_goaway, and marks
    // the initiator listener INBOUND so an inbound-only drain reaches it alone.
    bool drain_aware_initiator = false;
    // When nonzero, the responder's pool closes a tunnel idle for this long.
    uint32_t pool_idle_timeout_seconds = 0;
    // Re-checks the initiator's tunnel count every 100ms instead of every 10s.
    bool fast_initiator_maintenance = false;
    // When the initiator's list is set, the handshake runs over mutual TLS, and each end offers its
    // own list in order.
    std::vector<std::string> handshake_responder_alpn;
    std::vector<std::string> handshake_initiator_alpn;
    // When set, data requests run over their own mutual TLS session, with the reverse connection
    // cluster as the client and the initiator's rc:// listener as the server, offering these.
    std::vector<std::string> data_tls_alpn;
    // Scopes the responder's tunnels by tenant, and the cluster's hosts by the x-tenant-id header.
    bool tenant_isolation = false;
  };

  // Puts mutual TLS between the named listener as the server and the named cluster as the client,
  // each offering its own ALPN list.
  static void useMutualTls(envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                           absl::string_view listener_name, absl::string_view cluster_name,
                           const std::vector<std::string>& server_alpn,
                           const std::vector<std::string>& client_alpn) {
    const std::string certs =
        TestEnvironment::runfilesDirectory() + "/test/config/integration/certs/";
    auto* static_resources = bootstrap.mutable_static_resources();
    for (auto& listener : *static_resources->mutable_listeners()) {
      if (listener.name() != listener_name) {
        continue;
      }
      envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
      auto* common = tls_context.mutable_common_tls_context();
      auto* cert = common->add_tls_certificates();
      cert->mutable_certificate_chain()->set_filename(certs + "servercert.pem");
      cert->mutable_private_key()->set_filename(certs + "serverkey.pem");
      common->mutable_validation_context()->mutable_trusted_ca()->set_filename(certs +
                                                                               "cacert.pem");
      tls_context.mutable_require_client_certificate()->set_value(true);
      for (const std::string& protocol : server_alpn) {
        common->add_alpn_protocols(protocol);
      }
      auto* transport_socket = listener.mutable_filter_chains(0)->mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    }
    for (auto& cluster : *static_resources->mutable_clusters()) {
      if (cluster.name() != cluster_name) {
        continue;
      }
      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
      auto* common = tls_context.mutable_common_tls_context();
      auto* cert = common->add_tls_certificates();
      cert->mutable_certificate_chain()->set_filename(certs + "clientcert.pem");
      cert->mutable_private_key()->set_filename(certs + "clientkey.pem");
      common->mutable_validation_context()->mutable_trusted_ca()->set_filename(certs +
                                                                               "cacert.pem");
      for (const std::string& protocol : client_alpn) {
        common->add_alpn_protocols(protocol);
      }
      auto* transport_socket = cluster.mutable_transport_socket();
      transport_socket->set_name("envoy.transport_sockets.tls");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
    }
  }

  static void mutateHcm(envoy::config::listener::v3::Listener& listener,
                        const std::function<void(HttpConnectionManager&)>& mutate) {
    auto* filter = listener.mutable_filter_chains(0)->mutable_filters(0);
    HttpConnectionManager hcm;
    RELEASE_ASSERT(filter->typed_config().UnpackTo(&hcm), "");
    mutate(hcm);
    std::ignore = filter->mutable_typed_config()->PackFrom(hcm);
  }

  static void useHttp1Tunnels(envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                              const Http1TunnelConfig& config) {
    auto* static_resources = bootstrap.mutable_static_resources();
    for (auto& cluster : *static_resources->mutable_clusters()) {
      if (cluster.name() != "reverse_connection_cluster") {
        continue;
      }
      auto& protocol_options = *cluster.mutable_typed_extension_protocol_options();
      envoy::extensions::upstreams::http::v3::HttpProtocolOptions http_options;
      http_options.mutable_explicit_http_config()->mutable_http_protocol_options();
      if (config.pool_idle_timeout_seconds > 0) {
        http_options.mutable_common_http_protocol_options()->mutable_idle_timeout()->set_seconds(
            config.pool_idle_timeout_seconds);
      }
      std::ignore =
          protocol_options["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"].PackFrom(
              http_options);
      if (config.drain_aware_codec) {
        envoy::extensions::upstreams::http::reverse_tunnel::v3::ReverseTunnelUpstreamCodecOptions
            codec_options;
        codec_options.set_enable_drain_with_goaway(true);
        std::ignore = protocol_options["envoy.extensions.upstreams.http.reverse_tunnel.v3."
                                       "ReverseTunnelUpstreamCodecOptions"]
                          .PackFrom(codec_options);
      }
      if (config.tenant_isolation) {
        auto* cluster_config = cluster.mutable_cluster_type()->mutable_typed_config();
        envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
            rc_config;
        RELEASE_ASSERT(cluster_config->UnpackTo(&rc_config), "");
        rc_config.set_tenant_id_format("%REQ(x-tenant-id)%");
        std::ignore = cluster_config->PackFrom(rc_config);
      }
    }
    if (!config.handshake_initiator_alpn.empty()) {
      useMutualTls(bootstrap, "tunnel_listener", "tunnel_cluster", config.handshake_responder_alpn,
                   config.handshake_initiator_alpn);
    }
    if (!config.data_tls_alpn.empty()) {
      useMutualTls(bootstrap, "reverse_conn_listener", "reverse_connection_cluster",
                   config.data_tls_alpn, config.data_tls_alpn);
    }

    for (auto& listener : *static_resources->mutable_listeners()) {
      if (listener.name() == "egress_listener" && !config.retry_on_failure) {
        mutateHcm(listener, [](HttpConnectionManager& hcm) {
          hcm.mutable_route_config()
              ->mutable_virtual_hosts(0)
              ->mutable_routes(0)
              ->mutable_route()
              ->clear_retry_policy();
        });
      }
      if (listener.name() == "egress_listener" && config.connect_failure_retries > 0) {
        mutateHcm(listener, [&config](HttpConnectionManager& hcm) {
          auto* retry_policy = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route()
                                   ->mutable_retry_policy();
          retry_policy->set_retry_on("connect-failure");
          retry_policy->mutable_num_retries()->set_value(config.connect_failure_retries);
          retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_nanos(100000000);
          retry_policy->mutable_retry_back_off()->mutable_max_interval()->set_seconds(1);
        });
      }
      if (listener.name() == "reverse_conn_listener") {
        listener.mutable_address()->mutable_socket_address()->set_address(
            fmt::format("rc://test-node-id:test-cluster-id:test-tenant-id@tunnel_cluster:{}",
                        config.connection_count));
        if (config.initiator_max_requests_per_tunnel > 0) {
          mutateHcm(listener, [&config](HttpConnectionManager& hcm) {
            hcm.mutable_common_http_protocol_options()
                ->mutable_max_requests_per_connection()
                ->set_value(config.initiator_max_requests_per_tunnel);
          });
        }
        if (config.drain_aware_initiator) {
          listener.set_traffic_direction(envoy::config::core::v3::INBOUND);
          auto* filter = listener.mutable_filter_chains(0)->mutable_filters(0);
          envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager
              drain_aware;
          RELEASE_ASSERT(filter->typed_config().UnpackTo(drain_aware.mutable_hcm_config()), "");
          drain_aware.set_enable_drain_with_goaway(true);
          filter->set_name(
              "envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager");
          std::ignore = filter->mutable_typed_config()->PackFrom(drain_aware);
        }
      }
    }

    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.downstream_socket_interface" &&
          config.fast_initiator_maintenance) {
        envoy::extensions::bootstrap::reverse_tunnel::downstream_socket_interface::v3::
            DownstreamReverseConnectionSocketInterface initiator;
        RELEASE_ASSERT(extension.typed_config().UnpackTo(&initiator), "");
        initiator.mutable_maintain_interval()->set_nanos(100000000);
        std::ignore = extension.mutable_typed_config()->PackFrom(initiator);
      }
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface" &&
          (!config.lifecycle_log_path.empty() || config.tenant_isolation)) {
        envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
            UpstreamReverseConnectionSocketInterface responder;
        RELEASE_ASSERT(extension.typed_config().UnpackTo(&responder), "");
        if (!config.lifecycle_log_path.empty()) {
          envoy::extensions::access_loggers::file::v3::FileAccessLog file_log;
          file_log.set_path(config.lifecycle_log_path);
          file_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
              "%DYNAMIC_METADATA(envoy.reverse_tunnel.lifecycle:event)%\n");
          auto* access_log = responder.add_access_log();
          access_log->set_name("envoy.access_loggers.file");
          std::ignore = access_log->mutable_typed_config()->PackFrom(file_log);
        }
        if (config.tenant_isolation) {
          responder.mutable_enable_tenant_isolation()->set_value(true);
        }
        std::ignore = extension.mutable_typed_config()->PackFrom(responder);
      }
    }
  }

  // Starts the one Envoy that plays both roles and waits until every tunnel is parked on the
  // responder. Each initiator worker dials its own `connection_count` tunnels.
  void initializeHttp1Tunnels(const Http1TunnelConfig& config) {
    const uint32_t tunnel_listener_port = reserveTunnelListenerPort();
    const std::string loopback_addr = loopbackAddress();
    config_helper_.addConfigModifier([this, tunnel_listener_port, loopback_addr,
                                      config](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      configureReverseTunnelSetup(bootstrap, loopback_addr, tunnel_listener_port, "test-node-id",
                                  "test-cluster-id", "test-tenant-id", nullptr, nullptr,
                                  /*add_lua_host_id_filter=*/true, config.ping_interval_seconds);
      useHttp1Tunnels(bootstrap, config);
    });
    initialize();
    registerTestServerPorts({"tunnel_listener", "egress_listener"});
    const uint32_t tunnels = config.connection_count * concurrency_;
    test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(tunnels),
                                 std::chrono::milliseconds(5000));
    test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Eq(tunnels));
    codec_client_ = makeHttpConnection(lookupPort("egress_listener"));
  }

  // Reads a counter that exists from startup, so a misspelled name fails instead of reading 0.
  uint64_t counterValue(const std::string& name) {
    const auto counter = test_server_->counter(name);
    EXPECT_NE(nullptr, counter) << name;
    return counter == nullptr ? 0 : counter->value();
  }

  // The upstream socket interface creates this counter on the first fallback, so it is absent
  // until then. PoolMissFailsRequestsWithoutTunnel reads the same name after a fallback.
  uint64_t fallbackCount() {
    const auto counter = test_server_->counter(std::string(kFallbackCounter));
    return counter == nullptr ? 0 : counter->value();
  }
  static constexpr absl::string_view kFallbackCounter =
      "reverse_tunnel_acceptor.fallback_no_reverse_socket";

  // Waits until the lifecycle log holds at least `count` lines naming `event`. The server flushes
  // the file on a timer, so the file is polled until a bounded deadline fails the test.
  void waitForLifecycleEvents(const std::string& path, absl::string_view event, size_t count) {
    const MonotonicTime deadline = timeSystem().monotonicTime() + 2 * TestUtility::DefaultTimeout;
    while (true) {
      const size_t seen = lifecycleEventCount(path, event);
      if (seen >= count) {
        return;
      }
      ASSERT_LT(timeSystem().monotonicTime(), deadline) << "saw " << seen << " " << event;
      timeSystem().advanceTimeWait(std::chrono::milliseconds(50));
    }
  }

  // Counts the lines of the lifecycle log that name `event`, as flushed so far.
  size_t lifecycleEventCount(const std::string& path, absl::string_view event) {
    const absl::StatusOr<std::string> contents = api_->fileSystem().fileReadToEnd(path);
    size_t seen = 0;
    if (contents.ok()) {
      for (absl::string_view line : absl::StrSplit(*contents, '\n', absl::SkipEmpty())) {
        seen += line == event ? 1 : 0;
      }
    }
    return seen;
  }

  void drainListeners() {
    cleanupUpstreamAndDownstream();
    BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
        lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
    EXPECT_TRUE(drain_response->complete());
    EXPECT_EQ("200", drain_response->headers().getStatusValue());
    test_server_->waitForCounter("listener_manager.listener_stopped", Eq(3),
                                 std::chrono::milliseconds(5000));
  }

  const Http::TestRequestHeaderMapImpl post_headers_{{":method", "POST"},
                                                     {":path", "/test/long/url"},
                                                     {":scheme", "http"},
                                                     {":authority", "host"}};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseConnectionClusterHttp1IntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// A request and its response, both with bodies, cross one tunnel over HTTP/1.1 at both ends.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, RequestPerTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  initializeHttp1Tunnels({});

  auto response =
      sendRequestAndWaitForResponse(post_headers_, 1024, default_response_headers_, 512);
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1024U, upstream_request_->bodyLength());
  EXPECT_EQ(512U, response->body().size());

  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("cluster.reverse_connection_cluster.upstream_cx_http2_total"));
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("http.reverse_conn_initiator.downstream_cx_http2_total"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

// Sequential requests reuse the tunnel, which stays in the cluster's HTTP/1.1 pool.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, SequentialRequestsReuseTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  initializeHttp1Tunnels({});

  for (int i = 0; i < 3; ++i) {
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  EXPECT_EQ(3, counterValue("cluster.reverse_connection_cluster.upstream_rq_total"));
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(3, counterValue("http.reverse_conn_initiator.downstream_rq_http1_total"));
  EXPECT_EQ(1, counterValue("reverse_tunnel.handshake.accepted"));
  drainListeners();
}

// HTTP/1.1 does not multiplex, so requests in flight together each take their own tunnel.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, ConcurrentRequestsTakeOneTunnelEach) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.connection_count = 3;
  initializeHttp1Tunnels(config);

  std::vector<IntegrationStreamDecoderPtr> responses;
  for (int i = 0; i < 3; ++i) {
    responses.push_back(codec_client_->makeHeaderOnlyRequest(default_request_headers_));
  }
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  std::vector<FakeStreamPtr> upstream_requests(3);
  for (auto& upstream_request : upstream_requests) {
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request));
    ASSERT_TRUE(upstream_request->waitForEndStream(*dispatcher_));
  }

  // No request has an answer yet, so each holds its own tunnel.
  test_server_->waitForGauge("cluster.reverse_connection_cluster.upstream_rq_active", Eq(3));
  test_server_->waitForGauge("cluster.reverse_connection_cluster.upstream_cx_active", Eq(3));

  for (auto& upstream_request : upstream_requests) {
    upstream_request->encodeHeaders(default_response_headers_, true);
  }
  for (auto& response : responses) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  EXPECT_EQ(3, counterValue("cluster.reverse_connection_cluster.upstream_cx_http1_total"));
  EXPECT_EQ(3, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("cluster.reverse_connection_cluster.upstream_rq_retry"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

// A response with Connection: close retires its tunnel, so the next request takes another parked
// tunnel instead of reusing the closed one.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, ConnectionCloseRetiresTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.connection_count = 2;
  config.initiator_max_requests_per_tunnel = 1;
  initializeHttp1Tunnels(config);

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_max_requests_reached"));

  // The responder closes the tunnel itself on Connection: close and never pools it again.
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_destroy_local",
                               Eq(1));

  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(2, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  EXPECT_EQ(2, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("cluster.reverse_connection_cluster.upstream_rq_retry"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

// With the only tunnel busy, each request that finds no pooled connection and no parked tunnel
// fails with 503. Its connection attempt falls back to a standard socket and fails, and the pool
// fails the requests queued on it.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, PoolMissFailsRequestsWithoutTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.retry_on_failure = false;
  initializeHttp1Tunnels(config);

  auto busy_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  std::vector<IntegrationStreamDecoderPtr> missed_responses;
  for (int i = 0; i < 3; ++i) {
    missed_responses.push_back(codec_client_->makeHeaderOnlyRequest(default_request_headers_));
  }
  for (auto& response : missed_responses) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("503", response->headers().getStatusValue());
  }
  EXPECT_EQ(3,
            counterValue("cluster.reverse_connection_cluster.upstream_rq_pending_failure_eject"));
  EXPECT_GE(counterValue("cluster.reverse_connection_cluster.upstream_cx_connect_fail"), 1);
  EXPECT_GE(fallbackCount(), 1);

  // The busy tunnel is untouched and completes its request.
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(busy_response->waitForEndStream());
  EXPECT_EQ("200", busy_response->headers().getStatusValue());
  test_server_->waitForGauge("cluster.reverse_connection_cluster.upstream_cx_active", Eq(1));
  drainListeners();
}

// A tunnel that echoed RPING while parked still hands its first request to the initiator's AUTO
// codec as HTTP/1.1. `MutualTLSSurvivesRpingKeepalive` covers the echo itself, which happens before
// any codec sees the socket.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, Http1HandoffAfterRping) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  // 1s is the smallest ping interval the test helper takes. The first
  // ping waits a whole interval, so a case with the default 60s sends its request before any ping.
  config.ping_interval_seconds = 1;
  config.lifecycle_log_path = TestEnvironment::temporaryPath(
      fmt::format("reverse_tunnel_lifecycle_{}.log", TestUtility::uniqueFilename()));
  initializeHttp1Tunnels(config);
  ASSERT_NO_FATAL_FAILURE(waitForLifecycleEvents(config.lifecycle_log_path, "idle_ping_ack", 2));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  ASSERT_NO_FATAL_FAILURE(waitForLifecycleEvents(config.lifecycle_log_path, "socket_handoff", 1));
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_http1_total"));
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  drainListeners();
}

// Drain signaling is HTTP/2 only. With the drain-aware codec option set, an HTTP/1.1 cluster still
// builds the stock HTTP/1.1 codec, and an admin cluster drain leaves its tunnel serving requests.
// AdminClusterDrainStartsHttp2TunnelDrain is the HTTP/2 control.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, DrainSignalingSkipsHttp1Tunnels) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.drain_aware_codec = true;
  initializeHttp1Tunnels(config);

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());

  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/reverse_tunnel/drain_clusters", "", Http::CodecType::HTTP1,
      GetParam());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());

  // The admin call only posts the drain to the workers. This round trip runs on the one worker
  // after that post, so the zero read below sees the drain once it has run.
  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  EXPECT_EQ(0, counterValue("reverse_tunnel_upstream_codec.drain_started"));
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("http.reverse_conn_initiator.downstream_cx_http2_total"));
  drainListeners();
}

// With enable_drain_with_goaway, the initiator's drain-aware HCM dials a replacement as soon as an
// HTTP/1.1 tunnel drains. The draining tunnel stays pooled and serves its next request with
// Connection: close, and the request after that takes the replacement.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, DrainAwareInitiatorReplacesDrainingTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  // The listener-drain guard defaults to false. Pin it, since with it on a whole-listener drain
  // stops the initiator dialing, as ListenerDrainGuardDialsNoReplacement checks.
  config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                    "false");
  drain_strategy_ = Server::DrainStrategy::Immediate;
  // A long drain keeps the initiator's HCM from closing the tunnel on its own during the case.
  setDrainTime(std::chrono::seconds(600));
  Http1TunnelConfig config;
  config.drain_aware_initiator = true;
  initializeHttp1Tunnels(config);

  // The first request makes the initiator build the codec that the drain-aware HCM wraps.
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Only the initiator listener is INBOUND, so the responder's listeners keep running.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?graceful&skip_exit&inboundonly", "",
      Http::CodecType::HTTP1, GetParam());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(2),
                               std::chrono::milliseconds(5000));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Eq(2));

  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));

  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(2, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

// With the listener-drain guard on, a whole-listener drain stops the initiator dialing before its
// tunnels see the drain, so a draining HTTP/1.1 tunnel gets no replacement. It still finishes the
// request it carries, whose response has Connection: close, and the node then has no tunnel.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, ListenerDrainGuardDialsNoReplacement) {
  DISABLE_IF_ADMIN_DISABLED;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                    "true");
  drain_strategy_ = Server::DrainStrategy::Immediate;
  // A long drain keeps the initiator's HCM from closing the tunnel on its own during the case.
  setDrainTime(std::chrono::seconds(600));
  Http1TunnelConfig config;
  config.drain_aware_initiator = true;
  config.retry_on_failure = false;
  // A periodic maintenance check every 100ms would also dial a replacement without the guard.
  config.fast_initiator_maintenance = true;
  initializeHttp1Tunnels(config);

  // The request in flight makes the initiator build the codec that the drain-aware HCM wraps.
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Only the initiator listener is INBOUND, so the responder's listeners keep running.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners?graceful&skip_exit&inboundonly", "",
      Http::CodecType::HTTP1, GetParam());
  EXPECT_EQ("200", drain_response->headers().getStatusValue());
  // The tunnel's drain decision drops it from the initiator's connected tunnels.
  test_server_->waitForGauge("reverse_tunnel_initiator.cluster.tunnel_cluster.connected", Eq(0));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));

  // Stopping initiation removed the initiator's dial timer, so neither the drain notice nor a
  // maintenance check dials a replacement, which DrainAwareInitiatorReplacesDrainingTunnel sees
  // without the guard. The next request finds no tunnel.
  timeSystem().advanceTimeWait(std::chrono::seconds(1));
  EXPECT_EQ(1, counterValue("reverse_tunnel.handshake.accepted"));
  response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_GE(fallbackCount(), 1);
  drainListeners();
}

// A short pool idle_timeout closes a pooled tunnel that sits unused. The initiator dials its
// replacement at the next maintenance check, which parks a tunnel again for the next request.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, PoolIdleTimeoutReplacesTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.pool_idle_timeout_seconds = 1;
  config.fast_initiator_maintenance = true;
  initializeHttp1Tunnels(config);

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());

  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_idle_timeout", Eq(1),
                               std::chrono::milliseconds(5000));
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(2),
                               std::chrono::milliseconds(5000));
  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.test-node-id", Eq(1));

  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(2, counterValue("cluster.reverse_connection_cluster.upstream_cx_total"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

// Each responder worker keeps its own parked tunnels, and a request takes one only from the worker
// that handles it. Each of two initiator workers dials one tunnel, and the responder parks one on
// each of its two workers, so a second request in flight on one worker finds none.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, RequestUsesOnlyItsWorkersTunnels) {
  DISABLE_IF_ADMIN_DISABLED;
  concurrency_ = 2;
  Http1TunnelConfig config;
  config.retry_on_failure = false;
  // Only a parked tunnel gets RPING, so acks after the miss show the other worker's tunnel parked.
  config.ping_interval_seconds = 1;
  config.lifecycle_log_path = TestEnvironment::temporaryPath(
      fmt::format("reverse_tunnel_lifecycle_{}.log", TestUtility::uniqueFilename()));
  initializeHttp1Tunnels(config);
  for (int worker = 0; worker < 2; ++worker) {
    test_server_->waitForGauge(
        fmt::format("reverse_tunnel_acceptor.worker_{}.node.test-node-id", worker), Eq(1));
  }

  auto busy_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // The other worker still parks a tunnel to the node, but this request cannot take it.
  auto missed_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(missed_response->waitForEndStream());
  EXPECT_EQ("503", missed_response->headers().getStatusValue());
  EXPECT_EQ(1, fallbackCount());
  // The other worker's tunnel stays parked and keeps answering RPING. The log is one file written
  // in order, so once two later acks are flushed, any handoff the miss caused is flushed too.
  const size_t acks = lifecycleEventCount(config.lifecycle_log_path, "idle_ping_ack");
  ASSERT_NO_FATAL_FAILURE(
      waitForLifecycleEvents(config.lifecycle_log_path, "idle_ping_ack", acks + 2));
  EXPECT_EQ(1, lifecycleEventCount(config.lifecycle_log_path, "socket_handoff"));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(busy_response->waitForEndStream());
  EXPECT_EQ("200", busy_response->headers().getStatusValue());
  EXPECT_EQ(2, counterValue("reverse_tunnel.handshake.accepted"));
  drainListeners();
}

// The responder can send a request before the initiator has read the handshake response, so both
// can arrive in one read. The initiator serves that request without waiting for more bytes.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, RequestCoalescedWithHandshakeResponse) {
  DISABLE_IF_ADMIN_DISABLED;
  FakeUpstreamConfig responder_config(timeSystem());
  FakeUpstream responder(0, version_, responder_config);
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    configureReverseTunnelSetup(bootstrap, loopbackAddress(), /*tunnel_listener_port=*/0,
                                "test-node-id", "test-cluster-id", "test-tenant-id", nullptr,
                                nullptr,
                                /*add_lua_host_id_filter=*/true, /*ping_interval_seconds=*/60);
    useHttp1Tunnels(bootstrap, Http1TunnelConfig());
    for (auto& cluster : *bootstrap.mutable_static_resources()->mutable_clusters()) {
      if (cluster.name() == "tunnel_cluster") {
        cluster.mutable_load_assignment()
            ->mutable_endpoints(0)
            ->mutable_lb_endpoints(0)
            ->mutable_endpoint()
            ->mutable_address()
            ->mutable_socket_address()
            ->set_port_value(responder.localAddress()->ip()->port());
      }
    }
  });
  initialize();

  FakeRawConnectionPtr tunnel;
  ASSERT_TRUE(responder.waitForRawConnection(tunnel));
  ASSERT_TRUE(tunnel->waitForData(FakeRawConnection::waitForInexactMatch("\r\n\r\n")));
  tunnel->clearData();
  ASSERT_TRUE(tunnel->write("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n"
                            "GET /test/long/url HTTP/1.1\r\nhost: host\r\n\r\n"));

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(tunnel->waitForData(FakeRawConnection::waitForInexactMatch("HTTP/1.1 200 OK")));

  cleanupUpstreamAndDownstream();
  test_server_.reset();
  ASSERT_TRUE(tunnel->waitForDisconnect());
}

// A connect-failure retry turns a pool miss into a success once a tunnel frees within the retry
// budget. The second request misses while the only tunnel is busy, retries, and rides the tunnel
// after the first request completes.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, ConnectFailureRetryWaitsForFreeTunnel) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.connect_failure_retries = 10;
  initializeHttp1Tunnels(config);

  auto busy_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  FakeStreamPtr busy_request = std::move(upstream_request_);

  auto retried_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_rq_retry", Ge(1));
  EXPECT_GE(fallbackCount(), 1);

  busy_request->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(busy_response->waitForEndStream());
  EXPECT_EQ("200", busy_response->headers().getStatusValue());

  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(retried_response->waitForEndStream());
  EXPECT_EQ("200", retried_response->headers().getStatusValue());
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_rq_retry_success"));
  EXPECT_EQ(0, counterValue("cluster.reverse_connection_cluster.upstream_rq_retry_limit_exceeded"));
  EXPECT_EQ(1, counterValue("reverse_tunnel.handshake.accepted"));
  drainListeners();
}

// With tenant isolation, a pooled HTTP/1.1 tunnel serves only its own tenant. A request for another
// tenant of the same node fails while the tunnel sits idle in the pool, and the tunnel's own tenant
// still reuses it.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, TenantIsolationKeepsPooledTunnelToItsTenant) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.tenant_isolation = true;
  config.retry_on_failure = false;
  initializeHttp1Tunnels(config);

  Http::TestRequestHeaderMapImpl own_tenant = default_request_headers_;
  own_tenant.addCopy("x-tenant-id", "test-tenant-id");
  Http::TestRequestHeaderMapImpl other_tenant = default_request_headers_;
  other_tenant.addCopy("x-tenant-id", "other-tenant-id");

  auto response = sendRequestAndWaitForResponse(own_tenant, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());

  auto missed_response = codec_client_->makeHeaderOnlyRequest(other_tenant);
  ASSERT_TRUE(missed_response->waitForEndStream());
  EXPECT_EQ("503", missed_response->headers().getStatusValue());
  EXPECT_EQ(1, fallbackCount());

  response = sendRequestAndWaitForResponse(own_tenant, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  // The initiator saw one tunnel carry both of its tenant's requests and nothing else.
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(2, counterValue("http.reverse_conn_initiator.downstream_rq_http1_total"));
  EXPECT_EQ(1, counterValue("reverse_tunnel.handshake.accepted"));
  drainListeners();
}

// HTTP/1.1 tunnels over TLS. The handshake runs over mutual TLS, the initiator offers h2 before
// http/1.1, as one moving between protocols might, and the responder offers only h2, so h2 is the
// one protocol they share. That TLS session ends at handoff, and data requests run over a second
// mutual TLS session, in which the responder's cluster is the client. It offers http/1.1, since the
// initiator's AUTO codec speaks HTTP/2 for an h2 session. The handshake is an HTTP/1.1 exchange
// whatever ALPN picks.
TEST_P(ReverseConnectionClusterHttp1IntegrationTest, Http1TunnelOverMutualTls) {
  DISABLE_IF_ADMIN_DISABLED;
  Http1TunnelConfig config;
  config.handshake_responder_alpn = {"h2"};
  config.handshake_initiator_alpn = {"h2", "http/1.1"};
  config.data_tls_alpn = {"http/1.1"};
  initializeHttp1Tunnels(config);
  EXPECT_EQ(1, counterValue("cluster.tunnel_cluster.ssl.handshake"));

  auto response =
      sendRequestAndWaitForResponse(post_headers_, 1024, default_response_headers_, 512);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1024U, upstream_request_->bodyLength());
  EXPECT_EQ(512U, response->body().size());
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.ssl.handshake"));
  EXPECT_EQ(1, counterValue("cluster.reverse_connection_cluster.upstream_cx_http1_total"));
  EXPECT_EQ(0, counterValue("cluster.reverse_connection_cluster.upstream_cx_http2_total"));
  EXPECT_EQ(1, counterValue("http.reverse_conn_initiator.downstream_cx_http1_total"));
  EXPECT_EQ(0, fallbackCount());
  drainListeners();
}

} // namespace
} // namespace ReverseConnection
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy
