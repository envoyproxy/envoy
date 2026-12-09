#include <array>
#include <optional>
#include <thread>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/extensions/filters/network/reverse_tunnel/v3/drain_aware_hcm.pb.h"
#include "envoy/extensions/filters/network/reverse_tunnel/v3/reverse_tunnel.pb.h"
#include "envoy/extensions/transport_sockets/internal_upstream/v3/internal_upstream.pb.h"
#include "envoy/http/codec.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"

#include "test/common/http/http2/http2_frame.h"
#include "test/extensions/filters/network/reverse_tunnel/jwt_test_data.h"
#include "test/integration/integration.h"
#include "test/integration/utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
using testing::HasSubstr;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ReverseTunnel {
namespace {

class ReverseTunnelFilterIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public BaseIntegrationTest {
public:
  ReverseTunnelFilterIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::baseConfig()) {}

  void initialize() override {
    // Add common bootstrap extensions that are used across multiple tests.
    config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.reverse_tunnel.upstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.upstream_socket_interface.v3.UpstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
)EOF");

    if (use_custom_handshake_) {
      config_helper_.addBootstrapExtension(fmt::format(R"EOF(
name: envoy.bootstrap.reverse_tunnel.downstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
  custom_handshake:
    name: envoy.reverse_tunnel.initiator_handshake.http1
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface.HttpHandshakeConfig
      request_path: "{}"
)EOF",
                                                       downstream_handshake_request_path_));
    } else {
      config_helper_.addBootstrapExtension(fmt::format(R"EOF(
name: envoy.bootstrap.reverse_tunnel.downstream_socket_interface
typed_config:
  "@type": type.googleapis.com/envoy.extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface
  enable_detailed_stats: true
  http_handshake:
    request_path: "{}"
)EOF",
                                                       downstream_handshake_request_path_));
    }

    // Call parent initialize to complete setup.
    BaseIntegrationTest::initialize();
  }

  // Number of samples currently recorded in the initiator setup-latency histogram.
  uint64_t tunnelSetupTimeSampleCount() {
    auto histogram = test_server_->histogram("reverse_tunnel_initiator.tunnel_setup_time");
    if (histogram == nullptr) {
      return 0;
    }
    return TestUtility::readSampleCount(test_server_->server().dispatcher(), *histogram);
  }

protected:
  void addSetFilterStateFilter(const std::string& node_id = "integration-test-node",
                               const std::string& cluster_id = "integration-test-cluster",
                               const std::string& tenant_id = "integration-test-tenant") {
    std::string on_new_connection = "";
    if (!node_id.empty()) {
      on_new_connection += fmt::format(R"(
  - object_key: node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "{}")",
                                       node_id);
    }
    if (!cluster_id.empty()) {
      on_new_connection += fmt::format(R"(
  - object_key: cluster_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "{}")",
                                       cluster_id);
    }
    if (!tenant_id.empty()) {
      on_new_connection += fmt::format(R"(
  - object_key: tenant_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "{}")",
                                       tenant_id);
    }

    const std::string set_filter_state = fmt::format(R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:{}
)EOF",
                                                     on_new_connection);

    config_helper_.addConfigModifier(
        [set_filter_state](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          envoy::config::listener::v3::Filter filter;
          TestUtility::loadFromYaml(set_filter_state, filter);
          ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
          auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

          // Create a filter chain if one doesn't exist, otherwise clear existing filters.
          if (listener->filter_chains_size() == 0) {
            listener->add_filter_chains();
          } else {
            listener->mutable_filter_chains(0)->clear_filters();
          }

          // Add set_filter_state first.
          listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
        });
  }

  void addReverseTunnelFilter(bool auto_close_connections = false,
                              const std::string& request_path = "/reverse_connections/request",
                              const std::string& request_method = "GET",
                              const std::string& validation_config = "",
                              uint32_t max_connections_per_node = 0) {
    // The per-node cap now lives on the bootstrap upstream socket interface extension; the filter
    // only opts into enforcement via enable_connection_limit. A non-zero cap therefore enables
    // enable_connection_limit on the filter (at request_path indentation) and sets the limit on
    // the extension below.
    const std::string connection_limit_config =
        max_connections_per_node == 0 ? "" : "\n          enable_connection_limit: true";

    const std::string filter_config = fmt::format(
        R"EOF(
        name: envoy.filters.network.reverse_tunnel
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.reverse_tunnel.v3.ReverseTunnel
          ping_interval:
            seconds: 300
          auto_close_connections: {}
          request_path: "{}"
          request_method: {}{}{}
)EOF",
        auto_close_connections ? "true" : "false", request_path, request_method,
        connection_limit_config, validation_config.empty() ? "" : "\n" + validation_config);

    config_helper_.addConfigModifier(
        [filter_config](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          envoy::config::listener::v3::Filter filter;
          TestUtility::loadFromYaml(filter_config, filter);
          ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
          auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

          // Create a filter chain if one doesn't exist.
          if (listener->filter_chains_size() == 0) {
            listener->add_filter_chains();
          }

          // Add reverse tunnel filter (either as first filter or after existing filters).
          listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
        });

    // Configure the per-node cap on the bootstrap extension when rate limiting is requested.
    if (max_connections_per_node != 0) {
      config_helper_.addConfigModifier(
          [max_connections_per_node](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
            for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
              if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
                envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
                    UpstreamReverseConnectionSocketInterface config;
                std::ignore = extension.typed_config().UnpackTo(&config);
                config.set_max_connections_per_node(max_connections_per_node);
                std::ignore = extension.mutable_typed_config()->PackFrom(config);
                break;
              }
            }
          });
    }
  }

  std::string createTestPayload(const std::string& node_uuid = "integration-test-node",
                                const std::string& cluster_uuid = "integration-test-cluster",
                                const std::string& tenant_uuid = "integration-test-tenant") {
    UNREFERENCED_PARAMETER(node_uuid);
    UNREFERENCED_PARAMETER(cluster_uuid);
    UNREFERENCED_PARAMETER(tenant_uuid);
    return {};
  }

  std::string createHttpRequest(const std::string& method, const std::string& path,
                                const std::string& body = "") {
    std::string request = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    request += "Host: localhost\r\n";
    request += fmt::format("Content-Length: {}\r\n", body.length());
    request += "\r\n";
    request += body;
    return request;
  }

  std::string createHttpRequestWithRtHeaders(const std::string& method, const std::string& path,
                                             const std::string& node, const std::string& cluster,
                                             const std::string& tenant,
                                             const std::string& body = "") {
    std::string request = fmt::format("{} {} HTTP/1.1\r\n", method, path);
    request += "Host: localhost\r\n";
    request += fmt::format("{}: {}\r\n", "x-envoy-reverse-tunnel-node-id", node);
    request += fmt::format("{}: {}\r\n", "x-envoy-reverse-tunnel-cluster-id", cluster);
    request += fmt::format("{}: {}\r\n", "x-envoy-reverse-tunnel-tenant-id", tenant);
    request += fmt::format("Content-Length: {}\r\n", body.length());
    request += "\r\n";
    request += body;
    return request;
  }

  void runEndToEndReverseConnectionHandshakeScenario(bool drain_at_end = true);
  void drainReverseTunnelListenersAndAwaitStop();
  static envoy::config::listener::v3::Listener
  makeInitiatorListener(uint32_t reverse_connection_count);
  void addDrainingAwareReverseConnectionHcmListener(uint32_t reverse_connection_count = 1);
  void
  addDrainingAwareReverseConnectionHcmListenerWithMetadata(uint32_t reverse_connection_count = 1);
  void addDrainingAwareTcpHcmListenerWithMetadata();
  void addDrainingAwareHcmListenerWithMetadata(const std::string& listener_address_yaml);
  void completeReverseTunnelHandshake(FakeRawConnection& connection) const;
  void startHttp2Session(FakeRawConnection& connection) const;
  static FakeRawConnection::ValidatorFunction
  waitForHttp2FrameType(Http::Http2::Http2Frame::Type type);
  static size_t countHttp2Frames(absl::string_view data, Http::Http2::Http2Frame::Type type);
  // Reads the next frame starting at `offset` and advances it past the frame.
  static std::optional<Http::Http2::Http2Frame::Type> readFrameType(FakeRawConnection& connection,
                                                                    size_t& offset);
  static std::optional<Http::Http2::Http2Frame::Type> readFrameType(IntegrationTcpClient& client);

  static constexpr absl::string_view kTcpListenerName = "drain_aware_tcp_listener";
  static const char* frameTypeToString(Http::Http2::Http2Frame::Type type);
  static void logHttp2Frames(absl::string_view label, const std::string& data);

  std::string downstream_handshake_request_path_ =
      std::string(Extensions::Bootstrap::ReverseConnection::ReverseConnectionUtility::
                      DEFAULT_REVERSE_TUNNEL_REQUEST_PATH);
  std::string upstream_request_path_ =
      std::string(Extensions::Bootstrap::ReverseConnection::ReverseConnectionUtility::
                      DEFAULT_REVERSE_TUNNEL_REQUEST_PATH);
  // Selects the built-in HTTP/1 handshake through the custom_handshake extension path on both
  // ends instead of the default configuration path.
  bool use_custom_handshake_ = false;

  // Set log level to debug for this test class.
  LogLevelSetter log_level_setter_ = LogLevelSetter(spdlog::level::trace);
};

envoy::config::listener::v3::Listener
ReverseTunnelFilterIntegrationTest::makeInitiatorListener(uint32_t reverse_connection_count) {
  const std::string listener_yaml = fmt::format(R"EOF(
name: reverse_connection_listener
stat_prefix: reverse_conn_listener
address:
  socket_address:
    address: "rc://e2e-node:e2e-cluster:e2e-tenant@cluster_0:{}"
    port_value: 0
    resolver_name: envoy.resolvers.reverse_connection
filter_chains:
- filters:
  - name: envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.reverse_tunnel.v3.DrainAwareHttpConnectionManager
      hcm_config:
        stat_prefix: reverse_connection_hcm
        codec_type: HTTP2
        http2_protocol_options: {{}}
        route_config:
          name: local_route
          virtual_hosts:
          - name: local_service
            domains: ["*"]
            routes:
            - match:
                prefix: "/"
              direct_response:
                status: 200
        http_filters:
        - name: envoy.filters.http.router
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
)EOF",
                                                reverse_connection_count);
  envoy::config::listener::v3::Listener listener;
  TestUtility::loadFromYaml(listener_yaml, listener);
  return listener;
}

void ReverseTunnelFilterIntegrationTest::addDrainingAwareReverseConnectionHcmListener(
    uint32_t reverse_connection_count) {
  config_helper_.addConfigModifier(
      [reverse_connection_count](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        bootstrap.mutable_static_resources()->clear_listeners();
        *bootstrap.mutable_static_resources()->add_listeners() =
            makeInitiatorListener(reverse_connection_count);
      });
}

void ReverseTunnelFilterIntegrationTest::addDrainingAwareReverseConnectionHcmListenerWithMetadata(
    uint32_t reverse_connection_count) {
  addDrainingAwareHcmListenerWithMetadata(fmt::format(R"EOF(
name: reverse_connection_listener
address:
  socket_address:
    address: "rc://e2e-node:e2e-cluster:e2e-tenant@cluster_0:{}"
    port_value: 0
    resolver_name: envoy.resolvers.reverse_connection
)EOF",
                                                      reverse_connection_count));
}

void ReverseTunnelFilterIntegrationTest::addDrainingAwareTcpHcmListenerWithMetadata() {
  addDrainingAwareHcmListenerWithMetadata(
      fmt::format(R"EOF(
name: {}
address:
  socket_address:
    address: "{}"
    port_value: 0
)EOF",
                  kTcpListenerName, Network::Test::getLoopbackAddressString(GetParam())));
}

void ReverseTunnelFilterIntegrationTest::addDrainingAwareHcmListenerWithMetadata(
    const std::string& listener_address_yaml) {
  config_helper_.addConfigModifier(
      [listener_address_yaml](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        bootstrap.mutable_static_resources()->clear_listeners();

        // METADATA at 0.2s, soft GOAWAY at 0.4s, final GOAWAY at drain_timeout (0.8s).
        const std::string listener_yaml = absl::StrCat(listener_address_yaml, R"EOF(
filter_chains:
- filters:
  - name: envoy.filters.network.reverse_tunnel_drain_aware_http_connection_manager
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.reverse_tunnel.v3.DrainAwareHttpConnectionManager
      enable_drain_with_goaway: true
      hcm_config:
        stat_prefix: reverse_connection_hcm
        codec_type: HTTP2
        http2_protocol_options: {allow_metadata: true}
        drain_timeout: 0.8s
        route_config:
          name: local_route
          virtual_hosts:
          - name: local_service
            domains: ["*"]
            routes:
            - match:
                prefix: "/"
              direct_response:
                status: 200
        http_filters:
        - name: envoy.filters.http.router
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
      metadata_delay: 0.2s
      shutdown_notice_delay: 0.4s
)EOF");

        auto* listener = bootstrap.mutable_static_resources()->add_listeners();
        TestUtility::loadFromYaml(listener_yaml, *listener);
      });
}

void ReverseTunnelFilterIntegrationTest::completeReverseTunnelHandshake(
    FakeRawConnection& connection) const {
  std::string handshake_request;
  ASSERT_TRUE(connection.waitForData(FakeRawConnection::waitForInexactMatch("\r\n\r\n"),
                                     &handshake_request));
  EXPECT_THAT(handshake_request, HasSubstr("GET /reverse_connections/request HTTP/1.1"));
  EXPECT_THAT(handshake_request, HasSubstr("x-envoy-reverse-tunnel-node-id: e2e-node"));
  EXPECT_THAT(handshake_request, HasSubstr("x-envoy-reverse-tunnel-cluster-id: e2e-cluster"));
  EXPECT_THAT(handshake_request, HasSubstr("x-envoy-reverse-tunnel-tenant-id: e2e-tenant"));
  EXPECT_THAT(handshake_request, HasSubstr("x-envoy-reverse-tunnel-initiation-time:"));

  ASSERT_TRUE(connection.write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"));
}

void ReverseTunnelFilterIntegrationTest::startHttp2Session(FakeRawConnection& connection) const {
  ASSERT_TRUE(connection.write(Http::Http2::Http2Frame::Preamble, false));
  ASSERT_TRUE(
      connection.write(std::string(Http::Http2::Http2Frame::makeEmptySettingsFrame()), false));

  std::string server_preface;
  ASSERT_TRUE(connection.waitForData(
      FakeRawConnection::waitForAtLeastBytes(Http::Http2::Http2Frame::HeaderSize),
      &server_preface));
  connection.clearData();

  ASSERT_TRUE(connection.write(std::string(Http::Http2::Http2Frame::makeEmptySettingsFrame(
                                   Http::Http2::Http2Frame::SettingsFlags::Ack)),
                               false));
}

FakeRawConnection::ValidatorFunction
ReverseTunnelFilterIntegrationTest::waitForHttp2FrameType(Http::Http2::Http2Frame::Type type) {
  return [type](const std::string& data) -> bool { return countHttp2Frames(data, type) > 0; };
}

size_t ReverseTunnelFilterIntegrationTest::countHttp2Frames(absl::string_view data,
                                                            Http::Http2::Http2Frame::Type type) {
  size_t count = 0;
  size_t offset = 0;
  while (offset + Http::Http2::Http2Frame::HeaderSize <= data.size()) {
    Http::Http2::Http2Frame frame;
    frame.setHeader(data.substr(offset, Http::Http2::Http2Frame::HeaderSize));
    const size_t total_size = Http::Http2::Http2Frame::HeaderSize + frame.payloadSize();
    if (offset + total_size > data.size()) {
      break;
    }
    if (frame.type() == type) {
      ++count;
    }
    offset += total_size;
  }
  return count;
}

std::optional<Http::Http2::Http2Frame::Type>
ReverseTunnelFilterIntegrationTest::readFrameType(FakeRawConnection& connection, size_t& offset) {
  std::string data;
  if (!connection.waitForData(
          FakeRawConnection::waitForAtLeastBytes(offset + Http::Http2::Http2Frame::HeaderSize),
          &data)) {
    return std::nullopt;
  }
  Http::Http2::Http2Frame frame;
  frame.setHeader(absl::string_view(data).substr(offset, Http::Http2::Http2Frame::HeaderSize));
  const size_t frame_end = offset + Http::Http2::Http2Frame::HeaderSize + frame.payloadSize();
  if (!connection.waitForData(FakeRawConnection::waitForAtLeastBytes(frame_end), &data)) {
    return std::nullopt;
  }
  offset = frame_end;
  return frame.type();
}

std::optional<Http::Http2::Http2Frame::Type>
ReverseTunnelFilterIntegrationTest::readFrameType(IntegrationTcpClient& client) {
  if (!client.waitForData(Http::Http2::Http2Frame::HeaderSize)) {
    return std::nullopt;
  }
  Http::Http2::Http2Frame frame;
  frame.setHeader(client.data());
  const size_t frame_size = Http::Http2::Http2Frame::HeaderSize + frame.payloadSize();
  if (!client.waitForData(frame_size)) {
    return std::nullopt;
  }
  client.clearData(frame_size);
  return frame.type();
}

const char*
ReverseTunnelFilterIntegrationTest::frameTypeToString(Http::Http2::Http2Frame::Type type) {
  switch (type) {
  case Http::Http2::Http2Frame::Type::Data:
    return "DATA";
  case Http::Http2::Http2Frame::Type::Headers:
    return "HEADERS";
  case Http::Http2::Http2Frame::Type::Priority:
    return "PRIORITY";
  case Http::Http2::Http2Frame::Type::RstStream:
    return "RST_STREAM";
  case Http::Http2::Http2Frame::Type::Settings:
    return "SETTINGS";
  case Http::Http2::Http2Frame::Type::PushPromise:
    return "PUSH_PROMISE";
  case Http::Http2::Http2Frame::Type::Ping:
    return "PING";
  case Http::Http2::Http2Frame::Type::GoAway:
    return "GOAWAY";
  case Http::Http2::Http2Frame::Type::WindowUpdate:
    return "WINDOW_UPDATE";
  case Http::Http2::Http2Frame::Type::Continuation:
    return "CONTINUATION";
  case Http::Http2::Http2Frame::Type::Metadata:
    return "METADATA";
  }
  return "UNKNOWN";
}

void ReverseTunnelFilterIntegrationTest::logHttp2Frames(absl::string_view label,
                                                        const std::string& data) {
  ENVOY_LOG_MISC(debug, "reverse_tunnel_test: {} observed {} bytes", label, data.size());
  size_t offset = 0;
  while (offset + Http::Http2::Http2Frame::HeaderSize <= data.size()) {
    Http::Http2::Http2Frame frame;
    const absl::string_view frame_view(data.data() + offset, Http::Http2::Http2Frame::HeaderSize);
    frame.setHeader(frame_view);
    const size_t full_frame_size = Http::Http2::Http2Frame::HeaderSize + frame.payloadSize();
    if (offset + full_frame_size > data.size()) {
      ENVOY_LOG_MISC(debug,
                     "reverse_tunnel_test: {} has trailing partial frame at offset {} "
                     "(need {}, have {})",
                     label, offset, full_frame_size, data.size() - offset);
      break;
    }

    ENVOY_LOG_MISC(debug, "reverse_tunnel_test: {} frame type={} payload={} stream_id={}", label,
                   frameTypeToString(frame.type()), frame.payloadSize(), frame.streamId());
    offset += full_frame_size;
  }
}

void ReverseTunnelFilterIntegrationTest::runEndToEndReverseConnectionHandshakeScenario(
    bool drain_at_end) {
  const uint32_t upstream_port = GetParam() == Network::Address::IpVersion::v4 ? 15000 : 15001;
  const std::string loopback_addr =
      GetParam() == Network::Address::IpVersion::v4 ? "127.0.0.1" : "::1";

  config_helper_.addConfigModifier([this, upstream_port, loopback_addr](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()->clear_listeners();

    if (!bootstrap.has_admin()) {
      auto* admin = bootstrap.mutable_admin();
      auto* admin_address = admin->mutable_address()->mutable_socket_address();
      admin_address->set_address(loopback_addr);
      admin_address->set_port_value(0);
    }

    auto* upstream_listener = bootstrap.mutable_static_resources()->add_listeners();
    upstream_listener->set_name("upstream_listener");
    upstream_listener->mutable_address()->mutable_socket_address()->set_address(loopback_addr);
    upstream_listener->mutable_address()->mutable_socket_address()->set_port_value(upstream_port);

    auto* upstream_chain = upstream_listener->add_filter_chains();
    auto* rt_filter = upstream_chain->add_filters();
    rt_filter->set_name("envoy.filters.network.reverse_tunnel");

    envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
    rt_config.mutable_ping_interval()->set_seconds(300);
    rt_config.set_auto_close_connections(false);
    if (use_custom_handshake_) {
      auto* custom = rt_config.mutable_custom_handshake();
      custom->set_name("envoy.reverse_tunnel.responder_handshake.http1");
      envoy::extensions::filters::network::reverse_tunnel::v3::HttpHandshakeConfig http_config;
      http_config.set_request_path(upstream_request_path_);
      std::ignore = custom->mutable_typed_config()->PackFrom(http_config);
    } else {
      rt_config.set_request_path(upstream_request_path_);
      rt_config.set_request_method(envoy::config::core::v3::GET);
    }
    std::ignore = rt_filter->mutable_typed_config()->PackFrom(rt_config);

    auto* rc_listener = bootstrap.mutable_static_resources()->add_listeners();
    rc_listener->set_name("reverse_connection_listener");
    rc_listener->set_stat_prefix("reverse_conn_listener");
    auto* rc_address = rc_listener->mutable_address()->mutable_socket_address();
    rc_address->set_address("rc://e2e-node:e2e-cluster:e2e-tenant@upstream_cluster:1");
    rc_address->set_port_value(0);
    rc_address->set_resolver_name("envoy.resolvers.reverse_connection");

    auto* rc_chain = rc_listener->add_filter_chains();
    auto* echo_filter = rc_chain->add_filters();
    echo_filter->set_name("envoy.filters.network.echo");
    auto* echo_config = echo_filter->mutable_typed_config();
    echo_config->set_type_url("type.googleapis.com/envoy.extensions.filters.network.echo.v3.Echo");

    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->set_name("upstream_cluster");
    cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    cluster->mutable_load_assignment()->set_cluster_name("upstream_cluster");

    auto* locality = cluster->mutable_load_assignment()->add_endpoints();
    auto* lb_endpoint = locality->add_lb_endpoints();
    auto* endpoint = lb_endpoint->mutable_endpoint();
    auto* addr = endpoint->mutable_address()->mutable_socket_address();
    addr->set_address(loopback_addr);
    addr->set_port_value(upstream_port);
  });

  initialize();
  registerTestServerPorts({});

  ENVOY_LOG_MISC(info, "Waiting for reverse connections to be established.");
  timeSystem().advanceTimeWait(std::chrono::milliseconds(1000));

  test_server_->waitForGauge("reverse_tunnel_acceptor.nodes.e2e-node", Ge(1));
  test_server_->waitForGauge("reverse_tunnel_acceptor.clusters.e2e-cluster", Ge(1));

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Successful full-capacity setup must record a setup-latency sample.
  test_server_->waitUntilHistogramHasSamples("reverse_tunnel_initiator.tunnel_setup_time",
                                             std::chrono::milliseconds(5000));
  EXPECT_EQ(tunnelSetupTimeSampleCount(), 1);

  if (drain_at_end) {
    drainReverseTunnelListenersAndAwaitStop();
  }
}

void ReverseTunnelFilterIntegrationTest::drainReverseTunnelListenersAndAwaitStop() {
  BufferingStreamDecoderPtr admin_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  EXPECT_TRUE(admin_response->complete());
  EXPECT_EQ("200", admin_response->headers().getStatusValue());

  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(2));
}

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseTunnelFilterIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ReverseTunnelFilterIntegrationTest, ValidReverseTunnelRequest) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "integration-test-node",
                                     "integration-test-cluster", "integration-test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(http_request)) {
    // Server may have already sent the response and closed quickly; still verify response.
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }

  // Should receive HTTP 200 OK response.
  tcp_client->waitForData("HTTP/1.1 200 OK");

  // Since auto_close_connections: false, we need to close the connection manually.
  tcp_client->close();
}

TEST_P(ReverseTunnelFilterIntegrationTest, InvalidReverseTunnelRequest) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  std::string http_request = createHttpRequest("GET", "/health");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(http_request)) {
    // Server may have already sent the response and closed.
    tcp_client->waitForDisconnect();
    return;
  }
  // The request should pass through or be handled by other components; connection may close.
  tcp_client->waitForDisconnect();
}

TEST_P(ReverseTunnelFilterIntegrationTest, PartialRequestHandling) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  const std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "integration-test-node",
                                     "integration-test-cluster", "integration-test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));

  // Stream the body-less handshake in two parts. The server must wait for the full request before
  // responding.
  const std::string::size_type split = http_request.size() / 2;
  const std::string part1 = http_request.substr(0, split);
  const std::string part2 = http_request.substr(split);

  if (!tcp_client->write(part1, /*end_stream=*/false)) {
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }
  if (!tcp_client->write(part2, /*end_stream=*/false)) {
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }

  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

// A handshake request that carries a body is rejected with 400.
TEST_P(ReverseTunnelFilterIntegrationTest, HandshakeWithBodyRejected) {
  addReverseTunnelFilter();
  initialize();

  const std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "integration-test-node", "integration-test-cluster",
      "integration-test-tenant", "handshake-body");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(http_request)) {
    tcp_client->waitForData("HTTP/1.1 400 Bad Request");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 400 Bad Request");
  tcp_client->waitForDisconnect();
}

TEST_P(ReverseTunnelFilterIntegrationTest, WrongPathReturns404) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  // Test that requesting a different path than configured returns 404.
  // The default configuration uses "/reverse_connections/request" path.
  std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/custom/reverse", "integration-test-node",
                                     "integration-test-cluster", "integration-test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(http_request)) {
    // Server may have already sent the response and closed.
    tcp_client->waitForDisconnect();
    return;
  }

  // Should receive 404 Not Found response and connection should close.
  tcp_client->waitForData("HTTP/1.1 404 Not Found");
  tcp_client->waitForDisconnect();
}

TEST_P(ReverseTunnelFilterIntegrationTest, MissingNodeUuidRejection) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  // Missing node UUID header should trigger 400.
  std::string http_request =
      fmt::format("{} {} HTTP/1.1\r\nHost: localhost\r\n"
                  "x-envoy-reverse-tunnel-cluster-id: {}\r\n"
                  "x-envoy-reverse-tunnel-tenant-id: {}\r\nContent-Length: 0\r\n\r\n",
                  "GET", "/reverse_connections/request", "test-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(http_request)) {
    // Server may have already sent the response and closed.
    tcp_client->waitForData("HTTP/1.1 400 Bad Request");
    return;
  }

  // Should receive HTTP 400 Bad Request response for missing node UUID.
  tcp_client->waitForData("HTTP/1.1 400 Bad Request");
  tcp_client->waitForDisconnect();
}

// Filter accepts when method/path/headers match.
TEST_P(ReverseTunnelFilterIntegrationTest, AcceptsWhenHeadersPresent) {
  addReverseTunnelFilter();
  initialize();

  std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "integration-test-node",
                                     "integration-test-cluster", "integration-test-tenant");
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

TEST_P(ReverseTunnelFilterIntegrationTest, IgnoresFilterStateValues) {
  addReverseTunnelFilter();
  initialize();

  std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "integration-test-node",
                                     "integration-test-cluster", "integration-test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

// Integration test that verifies basic reverse tunnel handshake.
TEST_P(ReverseTunnelFilterIntegrationTest, BasicReverseTunnelHandshake) {
  // Configure the reverse tunnel filter with default settings.
  addReverseTunnelFilter();
  initialize();

  // Test reverse tunnel handshake and socket reuse functionality.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "test-node", "test-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));

  // Should receive HTTP 200 OK response from the reverse tunnel filter.
  tcp_client->waitForData("HTTP/1.1 200 OK");

  // Verify stats show successful reverse tunnel handshake.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Send a second request to test socket caching for different node IDs.
  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("listener_0"));
  std::string http_request2 = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "test-node-2", "test-cluster-2", "test-tenant-2");

  ASSERT_TRUE(tcp_client2->write(http_request2));
  tcp_client2->waitForData("HTTP/1.1 200 OK");

  // Verify additional handshake was processed.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(2));

  tcp_client->close();
  tcp_client2->close();
}

// End-to-end reverse connection handshake test where the downstream reverse connection listener
// (rc://) initiates a. connection to upstream listener running the reverse_tunnel filter. The
// downstream. side sends HTTP headers using the same helpers as the upstream expects, and the
// upstream. socket manager updates connection stats. We verify the gauges to confirm handshake
// success. The ping interval is kept at a very high value (5 minutes) to avoid ping timeout on
// accepted reverse connections.
TEST_P(ReverseTunnelFilterIntegrationTest, EndToEndReverseConnectionHandshake) {
  DISABLE_IF_ADMIN_DISABLED; // Test requires admin interface for draining listener.
  runEndToEndReverseConnectionHandshakeScenario();
}

TEST_P(ReverseTunnelFilterIntegrationTest, EndToEndReverseConnectionHandshakeCustomRequestPath) {
  DISABLE_IF_ADMIN_DISABLED;
  downstream_handshake_request_path_ = "/custom/reverse";
  upstream_request_path_ = downstream_handshake_request_path_;
  runEndToEndReverseConnectionHandshakeScenario();
}

// Both ends select the built-in HTTP/1 handshake through the custom_handshake extension path with
// the same non-default request path, so the handshake fails if either end ignores its typed config.
TEST_P(ReverseTunnelFilterIntegrationTest, EndToEndReverseConnectionHandshakeCustomHandshake) {
  DISABLE_IF_ADMIN_DISABLED;
  use_custom_handshake_ = true;
  downstream_handshake_request_path_ = "/custom/reverse";
  upstream_request_path_ = downstream_handshake_request_path_;
  runEndToEndReverseConnectionHandshakeScenario();
}

TEST_P(ReverseTunnelFilterIntegrationTest, AdminTunnelsEndpointListsEstablishedConnection) {
  DISABLE_IF_ADMIN_DISABLED;
  runEndToEndReverseConnectionHandshakeScenario(/*drain_at_end=*/false);

  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Ge(1));

  BufferingStreamDecoderPtr response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "GET", "/reverse_tunnel/tunnels", "",
                                         Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("text/plain", response->headers().getContentTypeValue());
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 1\n", response->body());

  drainReverseTunnelListenersAndAwaitStop();
}

TEST_P(ReverseTunnelFilterIntegrationTest, AdminTunnelsEndpointCountsTunnelsAfterListenerStop) {
  DISABLE_IF_ADMIN_DISABLED;
  runEndToEndReverseConnectionHandshakeScenario(/*drain_at_end=*/false);
  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Ge(1));

  drainReverseTunnelListenersAndAwaitStop();
  EXPECT_GE(test_server_->gauge("listener.reverse_conn_listener.downstream_cx_active")->value(), 1);

  BufferingStreamDecoderPtr response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "GET", "/reverse_tunnel/tunnels", "",
                                         Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 1\n", response->body());
}

TEST_P(ReverseTunnelFilterIntegrationTest, DrainingAwareHcmSendsGoAwayOnReverseConnections) {
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(1);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  initialize();

  FakeRawConnectionPtr reverse_conn_1;
  FakeRawConnectionPtr reverse_conn_2;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn_1));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn_2));

  completeReverseTunnelHandshake(*reverse_conn_1);
  completeReverseTunnelHandshake(*reverse_conn_2);

  // Give the reverse connection wrapper time to detach its temporary HTTP/1 handshake codec
  // before the test starts sending HTTP/2 bytes on the same socket.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  startHttp2Session(*reverse_conn_1);
  startHttp2Session(*reverse_conn_2);
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  reverse_conn_1->clearData();
  reverse_conn_2->clearData();
  BufferingStreamDecoderPtr admin_response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST", "/drain_listeners?graceful",
                                         "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(admin_response->complete());
  ASSERT_EQ("200", admin_response->headers().getStatusValue());

  std::string raw_data_conn_1;
  std::string raw_data_conn_2;
  ASSERT_TRUE(reverse_conn_1->waitForData(
      FakeRawConnection::waitForAtLeastBytes(Http::Http2::Http2Frame::HeaderSize), &raw_data_conn_1,
      std::chrono::milliseconds(2000)));
  ASSERT_TRUE(reverse_conn_2->waitForData(
      FakeRawConnection::waitForAtLeastBytes(Http::Http2::Http2Frame::HeaderSize), &raw_data_conn_2,
      std::chrono::milliseconds(2000)));
  const testing::AssertionResult goaway_conn_1 = reverse_conn_1->waitForData(
      waitForHttp2FrameType(Http::Http2::Http2Frame::Type::GoAway), &raw_data_conn_1);
  ASSERT_TRUE(goaway_conn_1);
  logHttp2Frames("conn1 goaway received", raw_data_conn_1);

  const testing::AssertionResult goaway_conn_2 = reverse_conn_2->waitForData(
      waitForHttp2FrameType(Http::Http2::Http2Frame::Type::GoAway), &raw_data_conn_2);
  ASSERT_TRUE(goaway_conn_2);
  logHttp2Frames("conn2 goaway received", raw_data_conn_2);

  EXPECT_TRUE(reverse_conn_1->close());
  EXPECT_TRUE(reverse_conn_2->close());
  // Advance simulated time past the 1s drain_time so the graceful drain completion timer fires.
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  // Confirm the full chain completed: workers stopped the listener and called.
  test_server_->waitForCounter("listener_manager.listener_stopped", Ge(1));
}

// With enable_drain_with_goaway and the drain delays configured, a graceful listener
// drain emits the three drain phases on the wire in order: a METADATA frame (client propagation)
// first, then a GOAWAY. The METADATA frame must arrive before any GOAWAY so the peer redials
// before being told to stop new streams.
TEST_P(ReverseTunnelFilterIntegrationTest, DrainingAwareHcmSendsMetadataThenGoAway) {
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(1);
  addDrainingAwareReverseConnectionHcmListenerWithMetadata(1);
  initialize();

  FakeRawConnectionPtr reverse_conn;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn));
  completeReverseTunnelHandshake(*reverse_conn);
  // Let the wrapper detach its HTTP/1 handshake codec before sending HTTP/2 bytes.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  startHttp2Session(*reverse_conn);
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  reverse_conn->clearData();

  BufferingStreamDecoderPtr admin_response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST", "/drain_listeners?graceful",
                                         "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(admin_response->complete());
  ASSERT_EQ("200", admin_response->headers().getStatusValue());

  // The drain key/value are HPACK-encoded inside the METADATA frame, so their content is verified
  // in the unit tests rather than here.
  size_t offset = 0;
  EXPECT_EQ(Http::Http2::Http2Frame::Type::Metadata, readFrameType(*reverse_conn, offset));
  EXPECT_EQ(Http::Http2::Http2Frame::Type::GoAway, readFrameType(*reverse_conn, offset));
  EXPECT_EQ(Http::Http2::Http2Frame::Type::GoAway, readFrameType(*reverse_conn, offset));

  EXPECT_TRUE(reverse_conn->close());
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  test_server_->waitForCounter("listener_manager.listener_stopped", Ge(1));
}

// When the peer (fake responder) sends only a stream-0 drain METADATA frame, the initiator
// redials a replacement tunnel while keeping the old tunnel open.
TEST_P(ReverseTunnelFilterIntegrationTest, InitiatorRedialsOnPeerDrainMetadata) {
  addDrainingAwareReverseConnectionHcmListenerWithMetadata(1);
  initialize();

  FakeRawConnectionPtr reverse_conn;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn));
  completeReverseTunnelHandshake(*reverse_conn);
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  startHttp2Session(*reverse_conn);
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  reverse_conn->clearData();

  Http::MetadataMap metadata_map = {{"envoy.reverse_tunnel.drain", "true"}};
  const auto metadata_frame = Http::Http2::Http2Frame::makeMetadataFrameFromMetadataMap(
      0, metadata_map, Http::Http2::Http2Frame::MetadataFlags::EndMetadata);
  ASSERT_TRUE(reverse_conn->write(std::string(metadata_frame)));

  // The initiator dials a replacement tunnel while the old tunnel remains open.
  FakeRawConnectionPtr replacement_conn;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(replacement_conn));
  completeReverseTunnelHandshake(*replacement_conn);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));
  EXPECT_TRUE(reverse_conn->connected());

  EXPECT_TRUE(reverse_conn->close());
  EXPECT_TRUE(replacement_conn->close());
}

// A non-reverse connection on the same config ignores the delays: it gets the soft GOAWAY right
// away and the final GOAWAY at drain_timeout, with no METADATA frame.
TEST_P(ReverseTunnelFilterIntegrationTest, DrainingAwareHcmNonReverseConnectionIgnoresDelays) {
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(1);
  addDrainingAwareTcpHcmListenerWithMetadata();
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort(std::string(kTcpListenerName)));
  ASSERT_TRUE(tcp_client->write(
      absl::StrCat(Http::Http2::Http2Frame::Preamble,
                   std::string(Http::Http2::Http2Frame::makeEmptySettingsFrame())),
      false));
  ASSERT_TRUE(tcp_client->waitForData(Http::Http2::Http2Frame::HeaderSize));
  ASSERT_TRUE(tcp_client->write(std::string(Http::Http2::Http2Frame::makeEmptySettingsFrame(
                                    Http::Http2::Http2Frame::SettingsFlags::Ack)),
                                false));
  tcp_client->clearData();

  BufferingStreamDecoderPtr admin_response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST", "/drain_listeners?graceful",
                                         "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(admin_response->complete());
  ASSERT_EQ("200", admin_response->headers().getStatusValue());

  EXPECT_EQ(Http::Http2::Http2Frame::Type::GoAway, readFrameType(*tcp_client));
  EXPECT_EQ(Http::Http2::Http2Frame::Type::GoAway, readFrameType(*tcp_client));

  tcp_client->close();
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  test_server_->waitForCounter("listener_manager.listener_stopped", Ge(1));
}

TEST_P(ReverseTunnelFilterIntegrationTest, AdminTunnelsEndpointCountDropsAsDrainedTunnelsClose) {
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(1);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  initialize();

  auto query_tunnels = [this]() {
    BufferingStreamDecoderPtr response =
        IntegrationUtil::makeSingleRequest(lookupPort("admin"), "GET", "/reverse_tunnel/tunnels",
                                           "", Http::CodecType::HTTP1, GetParam());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    return std::string(response->body());
  };

  FakeRawConnectionPtr reverse_conn_1;
  FakeRawConnectionPtr reverse_conn_2;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn_1));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(reverse_conn_2));
  completeReverseTunnelHandshake(*reverse_conn_1);
  completeReverseTunnelHandshake(*reverse_conn_2);
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  startHttp2Session(*reverse_conn_1);
  startHttp2Session(*reverse_conn_2);

  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Eq(2));
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 2\n", query_tunnels());

  BufferingStreamDecoderPtr admin_response =
      IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST", "/drain_listeners?graceful",
                                         "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(admin_response->complete());
  ASSERT_EQ("200", admin_response->headers().getStatusValue());
  ASSERT_TRUE(reverse_conn_1->waitForData(
      waitForHttp2FrameType(Http::Http2::Http2Frame::Type::GoAway), nullptr));
  ASSERT_TRUE(reverse_conn_2->waitForData(
      waitForHttp2FrameType(Http::Http2::Http2Frame::Type::GoAway), nullptr));

  // Draining tunnels stay counted until they actually close.
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 2\n", query_tunnels());

  ASSERT_TRUE(reverse_conn_1->close());
  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Eq(1));
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 1\n", query_tunnels());

  ASSERT_TRUE(reverse_conn_2->close());
  test_server_->waitForGauge("listener.reverse_conn_listener.downstream_cx_active", Eq(0));
  EXPECT_EQ("", query_tunnels());

  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  test_server_->waitForCounter("listener_manager.listener_stopped", Ge(1));
}

class ReverseTunnelDrainIntegrationTest : public Event::TestUsingSimulatedTime,
                                          public ReverseTunnelFilterIntegrationTest {
public:
  ReverseTunnelDrainIntegrationTest() {
    config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                      "true");
  }

protected:
  void verifyIdleTunnelReplacement(Server::DrainStrategy strategy,
                                   bool use_connection_events = true);
  void initializeIdleTunnelGrace();
  void initializeResponder(bool enable_drain_with_goaway = true, bool tenant_isolation = false);
  static std::optional<uint32_t> readUpstreamHeaders(IntegrationTcpClient& peer);
  std::optional<uint32_t> waitForUpstreamHeaders(IntegrationTcpClient& peer);
  static void acceptHttp2Session(IntegrationTcpClient& peer);
  void verifyLegacyResponderSelection(bool enable_drain_with_goaway);
  void verifyListenerDrainWithoutCodecOption(bool listener_drain_enabled);
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseTunnelDrainIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ReverseTunnelDrainIntegrationTest, HealthCheckFailureAndRecoveryKeepIdleTunnels) {
  DISABLE_IF_ADMIN_DISABLED;
  setDeterministicValue();
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    listener->set_drain_type(envoy::config::listener::v3::Listener::DEFAULT);
    auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initialize();

  FakeRawConnectionPtr first_tunnel;
  FakeRawConnectionPtr second_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(second_tunnel));
  completeReverseTunnelHandshake(*first_tunnel);
  completeReverseTunnelHandshake(*second_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  auto health_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/healthcheck/fail", "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(health_response->complete());
  ASSERT_EQ("200", health_response->headers().getStatusValue());
  // Exercise multiple maintenance intervals without creating an HTTP codec on either tunnel.
  // Health-check failure must not repeatedly close and replace the idle pool.
  for (int i = 0; i < 3; ++i) {
    timeSystem().advanceTimeWait(std::chrono::seconds(15));
    EXPECT_TRUE(first_tunnel->connected());
    EXPECT_TRUE(second_tunnel->connected());
    EXPECT_EQ(2, test_server_->gauge("http.reverse_connection_hcm.downstream_cx_active")->value());
    EXPECT_EQ(2, test_server_->counter("http.reverse_connection_hcm.downstream_cx_total")->value());
    EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());
  }

  health_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/healthcheck/ok", "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(health_response->complete());
  ASSERT_EQ("200", health_response->headers().getStatusValue());
  timeSystem().advanceTimeWait(std::chrono::seconds(15));
  EXPECT_TRUE(first_tunnel->connected());
  EXPECT_TRUE(second_tunnel->connected());
  EXPECT_EQ(2, test_server_->gauge("http.reverse_connection_hcm.downstream_cx_active")->value());
  test_server_.reset();
  ASSERT_TRUE(first_tunnel->waitForDisconnect());
  ASSERT_TRUE(second_tunnel->waitForDisconnect());
}

void ReverseTunnelDrainIntegrationTest::verifyListenerDrainWithoutCodecOption(
    bool listener_drain_enabled) {
  DISABLE_IF_ADMIN_DISABLED;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                    listener_drain_enabled ? "true" : "false");
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(600);
  setDeterministicValue();
  // enable_drain_with_goaway is unset (false); the peer is an ordinary HTTP/1 handshake server.
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  initialize();
  FakeRawConnectionPtr tunnel;
  FakeRawConnectionPtr retained_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(retained_tunnel));
  completeReverseTunnelHandshake(*tunnel);
  completeReverseTunnelHandshake(*retained_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));
  auto response = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST",
                                                     "/drain_listeners?graceful&skip_exit", "",
                                                     Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  ASSERT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForWorkerThreads();
  ASSERT_TRUE(tunnel->close());
  ASSERT_TRUE(tunnel->waitForDisconnect());
  // Wait for EOF cleanup and keep another socket registered while advancing maintenance.
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(1));
  EXPECT_TRUE(retained_tunnel->connected());
  timeSystem().advanceTimeWait(std::chrono::seconds(15));
  FakeRawConnectionPtr replacement;
  if (listener_drain_enabled) {
    EXPECT_FALSE(
        fake_upstreams_[0]->waitForRawConnection(replacement, std::chrono::milliseconds(10)));
  } else {
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(replacement));
    completeReverseTunnelHandshake(*replacement);
    test_server_->waitForCounter("http.reverse_connection_hcm.downstream_cx_total", Eq(3));
  }
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());
  test_server_.reset();
  ASSERT_TRUE(retained_tunnel->waitForDisconnect());
  if (replacement != nullptr) {
    ASSERT_TRUE(replacement->waitForDisconnect());
  }
}

TEST_P(ReverseTunnelDrainIntegrationTest, ListenerDrainStopsRedialsWithCodecOptionDisabled) {
  verifyListenerDrainWithoutCodecOption(/*listener_drain_enabled=*/true);
}

TEST_P(ReverseTunnelDrainIntegrationTest, DisabledListenerDrainGuardKeepsLegacyRedials) {
  verifyListenerDrainWithoutCodecOption(/*listener_drain_enabled=*/false);
}

TEST_P(ReverseTunnelDrainIntegrationTest, EnablingGuardDuringListenerDrainStopsRedials) {
  DISABLE_IF_ADMIN_DISABLED;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                    "false");
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(600);
  setDeterministicValue();
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* filter = bootstrap.mutable_static_resources()
                       ->mutable_listeners(0)
                       ->mutable_filter_chains(0)
                       ->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initialize();

  FakeRawConnectionPtr tunnel;
  FakeRawConnectionPtr retained_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(retained_tunnel));
  completeReverseTunnelHandshake(*tunnel);
  completeReverseTunnelHandshake(*retained_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));
  auto response = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST",
                                                     "/drain_listeners?graceful&skip_exit", "",
                                                     Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  ASSERT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForWorkerThreads();
  ASSERT_TRUE(tunnel->close());
  ASSERT_TRUE(tunnel->waitForDisconnect());
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(1));
  timeSystem().advanceTimeWait(std::chrono::seconds(15));

  // Draining with the guard off still redials. Hold this handshake across the runtime opt-in.
  FakeRawConnectionPtr replacement;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(replacement));
  response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST",
      "/runtime_modify?envoy.reloadable_features.reverse_tunnel_listener_drain=true", "",
      Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  ASSERT_EQ("200", response->headers().getStatusValue());
  completeReverseTunnelHandshake(*replacement);
  ASSERT_TRUE(replacement->waitForDisconnect());
  EXPECT_EQ(2, test_server_->counter("http.reverse_connection_hcm.downstream_cx_total")->value());

  // Keep the original socket registered while checking maintenance and subsequent guard rollback.
  for (const bool enable_guard : {true, false}) {
    if (!enable_guard) {
      response = IntegrationUtil::makeSingleRequest(
          lookupPort("admin"), "POST",
          "/runtime_modify?envoy.reloadable_features.reverse_tunnel_listener_drain=false", "",
          Http::CodecType::HTTP1, GetParam());
      ASSERT_TRUE(response->complete());
      ASSERT_EQ("200", response->headers().getStatusValue());
    }
    timeSystem().advanceTimeWait(std::chrono::seconds(15));
    FakeRawConnectionPtr unexpected_replacement;
    EXPECT_FALSE(fake_upstreams_[0]->waitForRawConnection(unexpected_replacement,
                                                          std::chrono::milliseconds(10)));
    EXPECT_TRUE(retained_tunnel->connected());
    EXPECT_EQ(1, test_server_->gauge("http.reverse_connection_hcm.downstream_cx_active")->value());
  }
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());
  test_server_.reset();
  ASSERT_TRUE(retained_tunnel->waitForDisconnect());
}

void ReverseTunnelDrainIntegrationTest::verifyIdleTunnelReplacement(Server::DrainStrategy strategy,
                                                                    bool use_connection_events) {
  using Http2Frame = Http::Http2::Http2Frame;
  drain_strategy_ = strategy;
  drain_time_ = std::chrono::seconds(9);
  if (!use_connection_events) {
    config_helper_.addRuntimeOverride("envoy.reloadable_features.use_connection_event_drain",
                                      "false");
  }
  // Maintenance runs at 11.499s; HCM's proactive idle close is at 7.499s.
  setDeterministicValue(1499);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* filter = bootstrap.mutable_static_resources()
                       ->mutable_listeners(0)
                       ->mutable_filter_chains(0)
                       ->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    auto* hcm = config.mutable_hcm_config();
    hcm->mutable_drain_timeout()->set_seconds(1);
    hcm->mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_routes(0)
        ->mutable_direct_response()
        ->mutable_body()
        ->set_inline_string("in-place response");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initialize();

  FakeRawConnectionPtr first_tunnel;
  FakeRawConnectionPtr second_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(second_tunnel));
  completeReverseTunnelHandshake(*first_tunnel);
  completeReverseTunnelHandshake(*second_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  const MonotonicTime update_start = timeSystem().monotonicTime();
  const auto original_listener = config_helper_.bootstrap().static_resources().listeners(0);
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([original_listener](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Restore the rc:// address so only the filter chain changes.
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    *listener = original_listener;
    auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.mutable_hcm_config()->set_stat_prefix("replacement_hcm");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  updated_config.setLds("2");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForWorkerThreads();

  FakeRawConnectionPtr first_replacement;
  FakeRawConnectionPtr second_replacement;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_replacement, std::chrono::seconds(1)));
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForRawConnection(second_replacement, std::chrono::seconds(1)));
  EXPECT_LT(timeSystem().monotonicTime() - update_start, std::chrono::seconds(1));
  // Keep both replacement handshakes pending while a request uses an old idle tunnel.
  ASSERT_FALSE(first_tunnel->waitForDisconnect(std::chrono::milliseconds(10)));
  ASSERT_TRUE(second_tunnel->connected());
  EXPECT_EQ(
      0, test_server_->counter("http.reverse_connection_hcm.downstream_cx_drain_close")->value());
  startHttp2Session(*first_tunnel);
  ASSERT_TRUE(first_tunnel->write(std::string(Http2Frame::makeRequest(1, "host", "/"))));
  ASSERT_TRUE(
      first_tunnel->waitForData(FakeRawConnection::waitForInexactMatch("in-place response")));
  test_server_->waitForCounter("http.reverse_connection_hcm.downstream_rq_total", Eq(1));

  completeReverseTunnelHandshake(*first_replacement);
  completeReverseTunnelHandshake(*second_replacement);
  test_server_->waitForGauge("http.replacement_hcm.downstream_cx_active", Eq(2));
  startHttp2Session(*first_replacement);
  ASSERT_TRUE(first_replacement->write(std::string(Http2Frame::makeRequest(1, "host", "/"))));
  ASSERT_TRUE(
      first_replacement->waitForData(FakeRawConnection::waitForInexactMatch("in-place response")));

  // Idle tunnels still close within the existing filter-chain drain window.
  timeSystem().advanceTimeWait(std::chrono::seconds(9));
  ASSERT_TRUE(first_tunnel->waitForDisconnect());
  ASSERT_TRUE(second_tunnel->waitForDisconnect());
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());
  test_server_.reset();
  ASSERT_TRUE(first_replacement->waitForDisconnect());
  ASSERT_TRUE(second_replacement->waitForDisconnect());
}

TEST_P(ReverseTunnelDrainIntegrationTest, InPlaceUpdateReplacesIdleTunnelsBeforeMaintenance) {
  verifyIdleTunnelReplacement(Server::DrainStrategy::Immediate);
}

TEST_P(ReverseTunnelDrainIntegrationTest, GradualInPlaceUpdateReplacesIdleTunnelsBeforeHcmClose) {
  verifyIdleTunnelReplacement(Server::DrainStrategy::Gradual);
}

TEST_P(ReverseTunnelDrainIntegrationTest,
       LegacyInPlaceUpdatePreservesIdleTunnelsDuringReplacement) {
  verifyIdleTunnelReplacement(Server::DrainStrategy::Immediate, /*use_connection_events=*/false);
}

TEST_P(ReverseTunnelDrainIntegrationTest,
       InPlaceUpdateDrainThenListenerStopReportsAndUnregistersTunnels) {
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(9);
  setDeterministicValue(1499);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* filter = bootstrap.mutable_static_resources()
                       ->mutable_listeners(0)
                       ->mutable_filter_chains(0)
                       ->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    auto* hcm = config.mutable_hcm_config();
    hcm->mutable_drain_timeout()->set_seconds(1);
    hcm->mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_routes(0)
        ->mutable_direct_response()
        ->mutable_body()
        ->set_inline_string("in-place response");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initialize();

  auto query_tunnels = [this]() {
    BufferingStreamDecoderPtr response =
        IntegrationUtil::makeSingleRequest(lookupPort("admin"), "GET", "/reverse_tunnel/tunnels",
                                           "", Http::CodecType::HTTP1, GetParam());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    return std::string(response->body());
  };

  FakeRawConnectionPtr first_tunnel;
  FakeRawConnectionPtr second_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(second_tunnel));
  completeReverseTunnelHandshake(*first_tunnel);
  completeReverseTunnelHandshake(*second_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  // Trigger an in-place filter chain update so replacement tunnels are accepted on the updated
  // listener while the original listener's drain group runs to completion.
  const auto original_listener = config_helper_.bootstrap().static_resources().listeners(0);
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([original_listener](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    *listener = original_listener;
    auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.mutable_hcm_config()->set_stat_prefix("replacement_hcm");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  updated_config.setLds("2");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForWorkerThreads();

  FakeRawConnectionPtr first_replacement;
  FakeRawConnectionPtr second_replacement;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_replacement, std::chrono::seconds(1)));
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForRawConnection(second_replacement, std::chrono::seconds(1)));
  completeReverseTunnelHandshake(*first_replacement);
  completeReverseTunnelHandshake(*second_replacement);
  test_server_->waitForGauge("http.replacement_hcm.downstream_cx_active", Eq(2));
  startHttp2Session(*first_replacement);
  startHttp2Session(*second_replacement);

  // Complete the in-place update's drain window so the old listener's drain group finishes.
  timeSystem().advanceTimeWait(std::chrono::seconds(9));
  ASSERT_TRUE(first_tunnel->waitForDisconnect());
  ASSERT_TRUE(second_tunnel->waitForDisconnect());
  test_server_->waitForWorkerThreads();
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 2\n", query_tunnels());

  // Stop the listener while the post-update tunnels remain open, detaching their parent handle.
  BufferingStreamDecoderPtr drain_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST", "/drain_listeners", "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(drain_response->complete());
  ASSERT_EQ("200", drain_response->headers().getStatusValue());
  test_server_->waitForCounter("listener_manager.listener_stopped", Eq(1));
  EXPECT_EQ(2, test_server_->gauge("http.replacement_hcm.downstream_cx_active")->value());

  // Querying /reverse_tunnel/tunnels while the detached tunnels are open must still report them.
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 2\n", query_tunnels());

  // Closing a detached tunnel must unregister it from the worker registry without leaving a
  // dangling pointer for subsequent /reverse_tunnel/tunnels queries.
  ASSERT_TRUE(first_replacement->close());
  test_server_->waitForGauge("http.replacement_hcm.downstream_cx_active", Eq(1));
  EXPECT_EQ("e2e-node:e2e-cluster:e2e-tenant: 1\n", query_tunnels());

  test_server_.reset();
  ASSERT_TRUE(second_replacement->waitForDisconnect());
}

void ReverseTunnelDrainIntegrationTest::initializeIdleTunnelGrace() {
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(9);
  setDeterministicValue(1499);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* filter = bootstrap.mutable_static_resources()
                       ->mutable_listeners(0)
                       ->mutable_filter_chains(0)
                       ->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    auto* hcm = config.mutable_hcm_config();
    hcm->mutable_drain_timeout()->set_seconds(1);
    hcm->mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_routes(0)
        ->mutable_direct_response()
        ->mutable_body()
        ->set_inline_string("handoff response");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initialize();
}

TEST_P(ReverseTunnelDrainIntegrationTest,
       FullListenerUpdateKeepsIdleTunnelsDuringSuccessorHandshake) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeIdleTunnelGrace();

  FakeRawConnectionPtr request_tunnel;
  FakeRawConnectionPtr idle_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(request_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(idle_tunnel));
  completeReverseTunnelHandshake(*request_tunnel);
  completeReverseTunnelHandshake(*idle_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  const auto original_listener = config_helper_.bootstrap().static_resources().listeners(0);
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([original_listener](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    *listener = original_listener;
    // A listener-level change forces full replacement, not an in-place filter-chain update.
    listener->mutable_per_connection_buffer_limit_bytes()->set_value(32768);
    auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.mutable_hcm_config()->set_stat_prefix("successor_hcm");
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  updated_config.setLds("2");
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(1));
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_in_place_updated")->value());

  FakeRawConnectionPtr first_successor;
  FakeRawConnectionPtr second_successor;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(first_successor));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(second_successor));
  // Hold the successor handshakes open while the old listener serves a new request.
  test_server_->waitForWorkerThreads();
  timeSystem().advanceTimeAndRun(std::chrono::seconds(1), *dispatcher_,
                                 Event::Dispatcher::RunType::NonBlock);
  ASSERT_FALSE(request_tunnel->waitForDisconnect(std::chrono::milliseconds(10)));
  ASSERT_TRUE(request_tunnel->connected());
  ASSERT_TRUE(idle_tunnel->connected());
  EXPECT_EQ(
      0, test_server_->counter("http.reverse_connection_hcm.downstream_cx_drain_close")->value());

  startHttp2Session(*request_tunnel);
  ASSERT_TRUE(request_tunnel->write(std::string(Http2Frame::makeRequest(1, "host", "/"))));
  ASSERT_TRUE(
      request_tunnel->waitForData(FakeRawConnection::waitForInexactMatch("handoff response")));
  test_server_->waitForCounter("http.reverse_connection_hcm.downstream_rq_total", Eq(1));

  completeReverseTunnelHandshake(*first_successor);
  completeReverseTunnelHandshake(*second_successor);
  test_server_->waitForGauge("http.successor_hcm.downstream_cx_active", Eq(2));
  startHttp2Session(*first_successor);
  ASSERT_TRUE(first_successor->write(std::string(Http2Frame::makeRequest(1, "host", "/"))));
  ASSERT_TRUE(
      first_successor->waitForData(FakeRawConnection::waitForInexactMatch("handoff response")));
  test_server_->waitForCounter("http.successor_hcm.downstream_rq_total", Eq(1));

  // HCM still closes the unused old tunnel in its original late drain window (7.499s).
  timeSystem().advanceTimeWait(std::chrono::seconds(7));
  ASSERT_TRUE(idle_tunnel->waitForDisconnect());
  test_server_->waitForCounter("http.reverse_connection_hcm.downstream_cx_drain_close", Ge(1));
  FakeRawConnectionPtr unexpected_tunnel;
  EXPECT_FALSE(
      fake_upstreams_[0]->waitForRawConnection(unexpected_tunnel, std::chrono::milliseconds(10)));
  if (unexpected_tunnel != nullptr) {
    EXPECT_TRUE(unexpected_tunnel->close());
  }
  test_server_.reset();
  ASSERT_TRUE(request_tunnel->waitForDisconnect());
  ASSERT_TRUE(first_successor->waitForDisconnect());
  ASSERT_TRUE(second_successor->waitForDisconnect());
}

TEST_P(ReverseTunnelDrainIntegrationTest, HotRestartParentDrainPreservesIdleTunnelGrace) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeIdleTunnelGrace();

  FakeRawConnectionPtr request_tunnel;
  FakeRawConnectionPtr idle_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(request_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(idle_tunnel));
  completeReverseTunnelHandshake(*request_tunnel);
  completeReverseTunnelHandshake(*idle_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  // Exercise the parent drain entry point used by hot restart, including stop-before-drain
  // ordering. The successor need not be ready for these existing idle tunnels to stay usable.
  test_server_->server().dispatcher().post([this]() { test_server_->server().drainListeners(); });
  ASSERT_TRUE(IntegrationUtil::runDispatcherUntil(
      *dispatcher_,
      [this]() {
        const auto stopped = test_server_->counter("listener_manager.listener_stopped");
        return stopped != nullptr && stopped->value() == 1;
      },
      "listener stop"));
  // If draining closes every idle tunnel, the stopped worker can exit. Keep these checks bounded
  // instead of waiting for that worker to acknowledge a simulated-time update.
  timeSystem().advanceTimeAndRun(std::chrono::seconds(1), *dispatcher_,
                                 Event::Dispatcher::RunType::NonBlock);
  ASSERT_FALSE(request_tunnel->waitForDisconnect(std::chrono::milliseconds(10)));
  ASSERT_TRUE(request_tunnel->connected());
  ASSERT_TRUE(idle_tunnel->connected());
  EXPECT_EQ(
      0, test_server_->counter("http.reverse_connection_hcm.downstream_cx_drain_close")->value());

  startHttp2Session(*request_tunnel);
  ASSERT_TRUE(request_tunnel->write(std::string(Http2Frame::makeRequest(1, "host", "/"))));
  ASSERT_TRUE(
      request_tunnel->waitForData(FakeRawConnection::waitForInexactMatch("handoff response")));
  test_server_->waitForCounter("http.reverse_connection_hcm.downstream_rq_total", Eq(1));

  // HCM still closes the unused old tunnel in its original late drain window (7.499s).
  timeSystem().advanceTimeWait(std::chrono::seconds(7));
  ASSERT_TRUE(idle_tunnel->waitForDisconnect());
  test_server_->waitForCounter("http.reverse_connection_hcm.downstream_cx_drain_close", Ge(1));
  FakeRawConnectionPtr unexpected_tunnel;
  EXPECT_FALSE(
      fake_upstreams_[0]->waitForRawConnection(unexpected_tunnel, std::chrono::milliseconds(10)));
  if (unexpected_tunnel != nullptr) {
    EXPECT_TRUE(unexpected_tunnel->close());
  }
  test_server_.reset();
  ASSERT_TRUE(request_tunnel->waitForDisconnect());
}

TEST_P(ReverseTunnelDrainIntegrationTest, DrainClosesIdleTunnelsAndPreservesActiveConnectStreams) {
  using Http2Frame = Http::Http2::Http2Frame;
  DISABLE_IF_ADMIN_DISABLED;
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(600);
  setDeterministicValue();
  setUpstreamCount(2);
  addDrainingAwareReverseConnectionHcmListener(/*reverse_connection_count=*/2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* resources = bootstrap.mutable_static_resources();
    auto* filter = resources->mutable_listeners(0)->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    auto* hcm = config.mutable_hcm_config();
    hcm->mutable_stream_idle_timeout()->set_seconds(0);
    hcm->mutable_drain_timeout()->set_seconds(1);
    ConfigHelper::setConnectConfig(*hcm, /*terminate_connect=*/true, /*allow_post=*/false);
    auto* route = hcm->mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
    route->mutable_route()->set_cluster("cluster_1");
    route->mutable_route()->mutable_timeout()->set_seconds(0);
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));

    envoy::config::cluster::v3::Cluster backend_cluster = resources->clusters(0);
    backend_cluster.set_name("cluster_1");
    backend_cluster.mutable_load_assignment()->set_cluster_name("cluster_1");
    resources->add_clusters()->Swap(&backend_cluster);
  });
  initialize();

  FakeRawConnectionPtr active_tunnel;
  FakeRawConnectionPtr idle_tunnel;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(active_tunnel));
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(idle_tunnel));
  completeReverseTunnelHandshake(*active_tunnel);
  completeReverseTunnelHandshake(*idle_tunnel);
  test_server_->waitForGauge("http.reverse_connection_hcm.downstream_cx_active", Eq(2));

  const auto make_connect = [](uint32_t stream_id) {
    auto frame = Http2Frame::makeEmptyHeadersFrame(stream_id, Http2Frame::HeadersFlags::EndHeaders);
    frame.appendHeaderWithoutIndexing({":method", "CONNECT"});
    frame.appendHeaderWithoutIndexing({":authority", "backend:443"});
    frame.adjustPayloadSize();
    return std::string(frame);
  };
  // The spare tunnel has completed its handshake but has never received an HTTP/2 preface.
  // The active tunnel terminates CONNECT at the initiator and carries raw backend TCP bytes.
  active_tunnel->clearData();
  ASSERT_TRUE(active_tunnel->write(absl::StrCat(
      Http2Frame::Preamble, std::string(Http2Frame::makeEmptySettingsFrame()), make_connect(1))));
  FakeRawConnectionPtr backend_connection;
  ASSERT_TRUE(fake_upstreams_[1]->waitForRawConnection(backend_connection));
  backend_connection->postToConnectionThread(
      [&backend_connection]() { backend_connection->connection().enableHalfClose(true); });
  ASSERT_TRUE(backend_connection->waitForDispatcherBarrier());
  ASSERT_TRUE(active_tunnel->waitForData(waitForHttp2FrameType(Http2Frame::Type::Headers)));
  ASSERT_TRUE(active_tunnel->write(
      std::string(Http2Frame::makeEmptySettingsFrame(Http2Frame::SettingsFlags::Ack))));
  active_tunnel->clearData();

  auto admin_response = IntegrationUtil::makeSingleRequest(lookupPort("admin"), "POST",
                                                           "/drain_listeners?graceful&skip_exit",
                                                           "", Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(admin_response->complete());
  ASSERT_EQ("200", admin_response->headers().getStatusValue());
  timeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  ASSERT_TRUE(idle_tunnel->waitForDisconnect());
  // Preserve the configured HCM grace period before the final GOAWAY.
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  const std::string expected_goaway =
      std::string(Http2Frame::makeEmptyGoAwayFrame(1, Http2Frame::ErrorCode::NoError));
  ASSERT_TRUE(active_tunnel->waitForData([expected_goaway](const std::string& data) {
    return data.find(expected_goaway) != std::string::npos;
  }));
  EXPECT_TRUE(active_tunnel->connected());

  // A new CONNECT after GOAWAY must not reach the backend. Data on the original stream also
  // synchronizes with the initiator's processing of the new stream's headers.
  ASSERT_TRUE(active_tunnel->write(
      absl::StrCat(make_connect(3), std::string(Http2Frame::makeDataFrame(1, "before")))));
  ASSERT_TRUE(backend_connection->waitForData(FakeRawConnection::waitForInexactMatch("before")));
  EXPECT_EQ(1, test_server_->counter("http.reverse_connection_hcm.downstream_rq_total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_cx_total")->value());

  // CONNECT continues in both directions after GOAWAY and finishes within the listener's drain
  // window. The HCM may reset tunneling streams near the deadline, so do not outlive that window.
  timeSystem().advanceTimeWait(std::chrono::seconds(60));
  ASSERT_TRUE(active_tunnel->write(
      std::string(Http2Frame::makeDataFrame(1, "after", Http2Frame::DataFlags::EndStream))));
  std::string request_bytes;
  ASSERT_TRUE(backend_connection->waitForData(11, &request_bytes));
  EXPECT_EQ("beforeafter", request_bytes);
  ASSERT_TRUE(backend_connection->waitForHalfClose());
  ASSERT_TRUE(backend_connection->write("finished during drain", true));
  ASSERT_TRUE(
      active_tunnel->waitForData(FakeRawConnection::waitForInexactMatch("finished during drain")));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_cx_total")->value());

  // Finish the listener drain before checking skip_exit: without it the completion callback
  // stops the listener only after the full 600s window, well after this CONNECT has finished.
  timeSystem().advanceTimeWait(std::chrono::seconds(600));
  test_server_->waitForWorkerThreads();
  // Neither closing an idle tunnel nor sending GOAWAY may replenish a draining listener's pool.
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());
  FakeRawConnectionPtr unexpected_tunnel;
  EXPECT_FALSE(
      fake_upstreams_[0]->waitForRawConnection(unexpected_tunnel, std::chrono::milliseconds(10)));
  if (unexpected_tunnel != nullptr) {
    EXPECT_TRUE(unexpected_tunnel->close());
  }
  test_server_.reset();
  EXPECT_TRUE(active_tunnel->waitForDisconnect());
  EXPECT_TRUE(backend_connection->waitForDisconnect());
}

void ReverseTunnelDrainIntegrationTest::initializeResponder(bool enable_drain_with_goaway,
                                                            bool tenant_isolation) {
  setDeterministicValue();
  addReverseTunnelFilter();
  config_helper_.addConfigModifier([enable_drain_with_goaway, tenant_isolation](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    if (tenant_isolation) {
      for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
        if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
          envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
              UpstreamReverseConnectionSocketInterface config;
          ASSERT_TRUE(extension.typed_config().UnpackTo(&config));
          config.mutable_enable_tenant_isolation()->set_value(true);
          ASSERT_TRUE(extension.mutable_typed_config()->PackFrom(config));
        }
      }
    }
    const std::string listener_yaml =
        fmt::format(R"EOF(
name: connect_listener
address:
  socket_address:
    address: "{}"
    port_value: 0
filter_chains:
- filters:
  - name: envoy.filters.network.http_connection_manager
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
      stat_prefix: connect_ingress
      stream_idle_timeout: 0s
      upgrade_configs:
      - upgrade_type: CONNECT
      route_config:
        name: connect_route
        virtual_hosts:
        - name: backend
          domains: ["*"]
          routes:
          - match:
              connect_matcher: {{}}
            route:
              cluster: reverse_connection_cluster
              timeout: 0s
              upgrade_configs:
              - upgrade_type: CONNECT
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
)EOF",
                    Network::Test::getLoopbackAddressString(GetParam()));
    TestUtility::loadFromYaml(listener_yaml,
                              *bootstrap.mutable_static_resources()->add_listeners());
    TestUtility::loadFromYaml(
        absl::StrCat(R"EOF(
name: reverse_connection_cluster
connect_timeout: 1s
lb_policy: CLUSTER_PROVIDED
cluster_type:
  name: envoy.clusters.reverse_connection
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
    host_id_format: "%REQ(x-tunnel-id)%"
)EOF",
                     tenant_isolation ? "    tenant_id_format: \"%REQ(x-tenant-id)%\"\n" : "",
                     R"EOF(
typed_extension_protocol_options:
  envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
    "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
    explicit_http_config:
      http2_protocol_options: {allow_metadata: true}
  envoy.extensions.upstreams.http.reverse_tunnel.v3.ReverseTunnelUpstreamCodecOptions:
    "@type": type.googleapis.com/envoy.extensions.upstreams.http.reverse_tunnel.v3.ReverseTunnelUpstreamCodecOptions
    enable_drain_with_goaway: )EOF",
                     enable_drain_with_goaway ? "true\n" : "false\n"),
        *bootstrap.mutable_static_resources()->add_clusters());
  });
  initialize();
  registerTestServerPorts({"listener_0", "connect_listener"});
}

std::optional<uint32_t>
ReverseTunnelDrainIntegrationTest::readUpstreamHeaders(IntegrationTcpClient& peer) {
  using Http2Frame = Http::Http2::Http2Frame;
  while (peer.data().size() >= Http2Frame::HeaderSize) {
    Http2Frame frame;
    frame.setHeader(absl::string_view(peer.data()).substr(0, Http2Frame::HeaderSize));
    const size_t frame_size = Http2Frame::HeaderSize + frame.payloadSize();
    if (peer.data().size() < frame_size) {
      break;
    }
    peer.clearData(frame_size);
    if (frame.type() == Http2Frame::Type::Headers) {
      return frame.streamId();
    }
  }
  return std::nullopt;
}

std::optional<uint32_t>
ReverseTunnelDrainIntegrationTest::waitForUpstreamHeaders(IntegrationTcpClient& peer) {
  Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
  do {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    if (auto stream = readUpstreamHeaders(peer); stream.has_value()) {
      return stream;
    }
  } while (bound.withinBound());
  return std::nullopt;
}

void ReverseTunnelDrainIntegrationTest::acceptHttp2Session(IntegrationTcpClient& peer) {
  using Http2Frame = Http::Http2::Http2Frame;
  ASSERT_TRUE(peer.waitForTcpResponse(testing::StartsWith(Http2Frame::Preamble)));
  peer.clearData(sizeof(Http2Frame::Preamble) - 1);
  ASSERT_TRUE(peer.write(absl::StrCat(
      std::string(Http2Frame::makeEmptySettingsFrame()),
      std::string(Http2Frame::makeEmptySettingsFrame(Http2Frame::SettingsFlags::Ack)))));
}

TEST_P(ReverseTunnelDrainIntegrationTest, ResponderSkipsDrainingInitiatorForNewConnectStreams) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeResponder();

  std::array<IntegrationTcpClientPtr, 3> peers;
  std::array<IntegrationTcpClientPtr, 3> held_clients;
  std::array<uint32_t, 3> held_streams;
  const auto connect_request = [](absl::string_view host_id) {
    return fmt::format("CONNECT backend:443 HTTP/1.1\r\nHost: backend:443\r\n"
                       "x-tunnel-id: {}\r\n\r\n",
                       host_id);
  };

  // Each peer models one initiator, with one active reverse tunnel and no idle spare socket.
  for (size_t i = 0; i < peers.size(); ++i) {
    peers[i] = makeTcpConnection(lookupPort("listener_0"));
    ASSERT_TRUE(peers[i]->write(
        createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                       fmt::format("node-{}", i), "initiator-cluster", "tenant")));
    ASSERT_TRUE(peers[i]->waitForTcpResponse(HasSubstr("200 OK")));
    peers[i]->clearData();
    held_clients[i] = makeTcpConnection(lookupPort("connect_listener"));
    ASSERT_TRUE(held_clients[i]->write(connect_request(fmt::format("node-{}", i))));
    ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peers[i]));
    const auto stream = waitForUpstreamHeaders(*peers[i]);
    ASSERT_TRUE(stream.has_value());
    held_streams[i] = *stream;
    ASSERT_TRUE(peers[i]->write(std::string(Http2Frame::makeHeadersFrameWithStatus(
        "200", *stream, Http2Frame::HeadersFlags::EndHeaders))));
    ASSERT_TRUE(held_clients[i]->waitForTcpResponse(HasSubstr("200")));
    held_clients[i]->clearData();
  }

  ASSERT_TRUE(peers[0]->write(std::string(
      Http2Frame::makeEmptyGoAwayFrame(held_streams[0], Http2Frame::ErrorCode::NoError))));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));

  std::array<size_t, 3> new_streams{};
  for (size_t i = 0; i < 6; ++i) {
    auto client = makeTcpConnection(lookupPort("connect_listener"));
    ASSERT_TRUE(client->write(connect_request("initiator-cluster")));
    size_t selected_peer = peers.size();
    std::optional<uint32_t> stream;
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    do {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
      for (size_t j = 0; j < peers.size(); ++j) {
        stream = readUpstreamHeaders(*peers[j]);
        if (stream.has_value()) {
          selected_peer = j;
          break;
        }
      }
    } while (!stream.has_value() && bound.withinBound());
    ASSERT_TRUE(stream.has_value()) << client->data();
    ASSERT_NE(0, selected_peer);
    ++new_streams[selected_peer];
    ASSERT_TRUE(peers[selected_peer]->write(
        absl::StrCat(std::string(Http2Frame::makeHeadersFrameWithStatus(
                         "200", *stream, Http2Frame::HeadersFlags::EndHeaders)),
                     std::string(Http2Frame::makeDataFrame(*stream, "fresh",
                                                           Http2Frame::DataFlags::EndStream)))));
    ASSERT_TRUE(client->waitForTcpResponse(HasSubstr("fresh")));
    client->close();
  }
  EXPECT_EQ(0, new_streams[0]);
  EXPECT_GT(new_streams[1], 0);
  EXPECT_GT(new_streams[2], 0);
  EXPECT_EQ(3,
            test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_total")->value());

  timeSystem().advanceTimeWait(std::chrono::seconds(600));
  ASSERT_TRUE(held_clients[0]->write("request after drain window"));
  ASSERT_TRUE(peers[0]->waitForTcpResponse(HasSubstr("request after drain window")));
  ASSERT_TRUE(peers[0]->write(
      std::string(Http2Frame::makeDataFrame(held_streams[0], "response after drain window"))));
  ASSERT_TRUE(held_clients[0]->waitForTcpResponse(HasSubstr("response after drain window")));
  for (auto& client : held_clients) {
    client->close();
  }
  for (auto& peer : peers) {
    peer->close();
  }
}

TEST_P(ReverseTunnelDrainIntegrationTest,
       ResponderAdminDrainReplacesTunnelAndPreservesActiveConnect) {
  DISABLE_IF_ADMIN_DISABLED;
#ifdef ENVOY_ENABLE_UHV
  // UHV builds normalize CONNECT pseudo-headers in the header validator.
  config_helper_.addRuntimeOverride("envoy.reloadable_features.enable_universal_header_validator",
                                    "true");
#endif
  initializeResponder();

  envoy::config::cluster::v3::Cluster transport_cluster;
  TestUtility::loadFromYaml(fmt::format(R"YAML(
name: responder_transport
connect_timeout: 5s
load_assignment:
  cluster_name: responder_transport
  endpoints:
  - lb_endpoints:
    - endpoint:
        address:
          socket_address:
            address: "{}"
            port_value: {}
)YAML",
                                        Network::Test::getLoopbackAddressString(GetParam()),
                                        lookupPort("listener_0")),
                            transport_cluster);
  absl::Notification cluster_added;
  test_server_->server().dispatcher().post([this, &transport_cluster, &cluster_added]() {
    const auto result =
        test_server_->server().clusterManager().addOrUpdateCluster(transport_cluster, "1");
    EXPECT_TRUE(result.ok()) << result.status();
    if (result.ok()) {
      EXPECT_TRUE(*result);
    }
    cluster_added.Notify();
  });
  cluster_added.WaitForNotification();
  test_server_->waitForWorkerThreads();

  ConfigHelper initiator_config(GetParam(), config_helper_.bootstrap());
  initiator_config.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->add_listeners();
    *listener = makeInitiatorListener(/*reverse_connection_count=*/1);
    listener->set_name("real_initiator");
    listener->set_stat_prefix("real_initiator");
    listener->mutable_address()->mutable_socket_address()->set_address(
        "rc://e2e-node:e2e-cluster:e2e-tenant@responder_transport:1");
    auto* filter = listener->mutable_filter_chains(0)->mutable_filters(0);
    envoy::extensions::filters::network::reverse_tunnel::v3::DrainAwareHttpConnectionManager config;
    ASSERT_TRUE(filter->typed_config().UnpackTo(&config));
    config.set_enable_drain_with_goaway(true);
    auto* hcm = config.mutable_hcm_config();
    hcm->set_stat_prefix("real_initiator");
    hcm->mutable_http2_protocol_options()->set_allow_metadata(true);
    hcm->mutable_stream_idle_timeout()->set_seconds(0);
    ConfigHelper::setConnectConfig(*hcm, /*terminate_connect=*/true, /*allow_post=*/false);
    auto* route = hcm->mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
    route->mutable_route()->set_cluster("cluster_0");
    route->mutable_route()->mutable_timeout()->set_seconds(0);
    ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  });
  initiator_config.setLds("2");
  test_server_->waitForCounter("listener_manager.listener_create_success", Eq(3));
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(1));
  test_server_->waitForGauge("http.real_initiator.downstream_cx_active", Eq(1));

  const std::string connect_request = "CONNECT backend:443 HTTP/1.1\r\nHost: backend:443\r\n"
                                      "x-tunnel-id: e2e-node\r\n\r\n";
  auto old_client = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(old_client->write(connect_request));
  FakeRawConnectionPtr old_backend;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(old_backend));
  ASSERT_TRUE(old_client->waitForTcpResponse(HasSubstr("200")));
  old_client->clearData();
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_total", Eq(1));

  const auto response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST",
      "/reverse_tunnel/drain_clusters?cluster=reverse_connection_cluster&drain_time_ms=1000", "",
      Http::CodecType::HTTP1, GetParam());
  ASSERT_TRUE(response->complete());
  ASSERT_EQ("200", response->headers().getStatusValue());
  // The actual initiator receives the responder's drain METADATA and establishes a replacement.
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Eq(2));
  test_server_->waitForGauge("http.real_initiator.downstream_cx_active", Eq(2));
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));

  auto new_client = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(new_client->write(connect_request));
  FakeRawConnectionPtr new_backend;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(new_backend));
  ASSERT_TRUE(new_client->waitForTcpResponse(HasSubstr("200")));
  new_client->clearData();
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_total", Eq(2));
  test_server_->waitForCounter("http.real_initiator.downstream_rq_total", Eq(2));
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_stopped")->value());

  // Both CONNECT streams carry bytes after the responder's drain deadline. The original upstream
  // connection stays occupied while a second upstream connection carries the fresh stream.
  timeSystem().advanceTimeWait(std::chrono::seconds(60));
  ASSERT_TRUE(old_client->write("old request"));
  ASSERT_TRUE(old_backend->waitForData(FakeRawConnection::waitForInexactMatch("old request")));
  ASSERT_TRUE(old_backend->write("old response"));
  ASSERT_TRUE(old_client->waitForTcpResponse(HasSubstr("old response")));
  ASSERT_TRUE(new_client->write("new request"));
  ASSERT_TRUE(new_backend->waitForData(FakeRawConnection::waitForInexactMatch("new request")));
  ASSERT_TRUE(new_backend->write("new response"));
  ASSERT_TRUE(new_client->waitForTcpResponse(HasSubstr("new response")));
  EXPECT_EQ(2, test_server_->counter("reverse_tunnel.handshake.accepted")->value());
  old_client->close();
  new_client->close();
  test_server_.reset();
  EXPECT_TRUE(old_backend->waitForDisconnect());
  EXPECT_TRUE(new_backend->waitForDisconnect());
}

TEST_P(ReverseTunnelDrainIntegrationTest, DrainingNodeIdKeepsTenantsIsolated) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeResponder(/*enable_drain_with_goaway=*/true, /*tenant_isolation=*/true);
  const auto request = [](absl::string_view tenant) {
    return fmt::format("CONNECT backend:443 HTTP/1.1\r\nHost: backend:443\r\n"
                       "x-tunnel-id: shared-node\r\nx-tenant-id: {}\r\n\r\n",
                       tenant);
  };
  std::array<IntegrationTcpClientPtr, 2> peers;
  std::array<IntegrationTcpClientPtr, 2> held_clients;
  std::array<uint32_t, 2> held_streams;
  for (size_t i = 0; i < peers.size(); ++i) {
    const std::string tenant = fmt::format("tenant-{}", i);
    peers[i] = makeTcpConnection(lookupPort("listener_0"));
    ASSERT_TRUE(peers[i]->write(createHttpRequestWithRtHeaders(
        "GET", "/reverse_connections/request", "shared-node", "shared-cluster", tenant)));
    ASSERT_TRUE(peers[i]->waitForTcpResponse(HasSubstr("200 OK")));
    peers[i]->clearData();
    held_clients[i] = makeTcpConnection(lookupPort("connect_listener"));
    ASSERT_TRUE(held_clients[i]->write(request(tenant)));
    ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peers[i]));
    const auto stream = waitForUpstreamHeaders(*peers[i]);
    ASSERT_TRUE(stream.has_value());
    held_streams[i] = *stream;
    ASSERT_TRUE(peers[i]->write(std::string(Http2Frame::makeHeadersFrameWithStatus(
        "200", *stream, Http2Frame::HeadersFlags::EndHeaders))));
    ASSERT_TRUE(held_clients[i]->waitForTcpResponse(HasSubstr("200")));
    held_clients[i]->clearData();
  }

  ASSERT_TRUE(peers[0]->write(std::string(
      Http2Frame::makeEmptyGoAwayFrame(held_streams[0], Http2Frame::ErrorCode::NoError))));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));
  auto rejected = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(rejected->write(request("tenant-0")));
  ASSERT_TRUE(rejected->waitForTcpResponse(HasSubstr("503")));
  test_server_->waitForCounter(
      "cluster.reverse_connection_cluster.upstream_rq_all_tunnels_draining", Eq(1));
  const auto fallback = test_server_->counter("reverse_tunnel_acceptor.fallback_no_reverse_socket");
  EXPECT_TRUE(fallback == nullptr || fallback->value() == 0);

  // The same node ID in another tenant remains eligible.
  auto accepted = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(accepted->write(request("tenant-1")));
  const auto fresh_stream = waitForUpstreamHeaders(*peers[1]);
  ASSERT_TRUE(fresh_stream.has_value());
  ASSERT_TRUE(peers[1]->write(
      absl::StrCat(std::string(Http2Frame::makeHeadersFrameWithStatus(
                       "200", *fresh_stream, Http2Frame::HeadersFlags::EndHeaders)),
                   std::string(Http2Frame::makeDataFrame(*fresh_stream, "isolated",
                                                         Http2Frame::DataFlags::EndStream)))));
  ASSERT_TRUE(accepted->waitForTcpResponse(HasSubstr("isolated")));

  ASSERT_TRUE(held_clients[0]->write("existing stream"));
  ASSERT_TRUE(peers[0]->waitForTcpResponse(HasSubstr("existing stream")));
  rejected->close();
  accepted->close();
  for (auto& client : held_clients) {
    client->close();
  }
  for (auto& peer : peers) {
    peer->close();
  }
}

void ReverseTunnelDrainIntegrationTest::verifyLegacyResponderSelection(
    bool enable_drain_with_goaway) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeResponder(enable_drain_with_goaway);
  const std::string request = "CONNECT backend:443 HTTP/1.1\r\nHost: backend:443\r\n"
                              "x-tunnel-id: legacy-node\r\n\r\n";
  auto peer = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(peer->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "legacy-node", "legacy-cluster", "tenant")));
  ASSERT_TRUE(peer->waitForTcpResponse(HasSubstr("200 OK")));
  peer->clearData();
  auto held_client = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(held_client->write(request));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peer));
  const auto stream = waitForUpstreamHeaders(*peer);
  ASSERT_TRUE(stream.has_value());
  ASSERT_TRUE(peer->write(std::string(Http2Frame::makeHeadersFrameWithStatus(
      "200", *stream, Http2Frame::HeadersFlags::EndHeaders))));
  ASSERT_TRUE(held_client->waitForTcpResponse(HasSubstr("200")));
  ASSERT_TRUE(peer->write(
      std::string(Http2Frame::makeEmptyGoAwayFrame(*stream, Http2Frame::ErrorCode::NoError))));
  test_server_->waitForCounter("cluster.reverse_connection_cluster.upstream_cx_close_notify",
                               Eq(1));

  // The node is still selected. Opening another connection reaches the legacy fallback path.
  auto client = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(client->write(request));
  ASSERT_TRUE(client->waitForTcpResponse(HasSubstr("503")));
  test_server_->waitForCounter("reverse_tunnel_acceptor.fallback_no_reverse_socket", Eq(1));
  EXPECT_EQ(0, test_server_
                   ->counter("cluster.reverse_connection_cluster.upstream_rq_all_tunnels_draining")
                   ->value());
  client->close();
  held_client->close();
  peer->close();
}

TEST_P(ReverseTunnelDrainIntegrationTest, DisabledCodecOptionKeepsDrainingNodeSelectable) {
  verifyLegacyResponderSelection(/*enable_drain_with_goaway=*/false);
}

TEST_P(ReverseTunnelDrainIntegrationTest, DisabledListenerDrainGuardKeepsDrainingNodeSelectable) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.reverse_tunnel_listener_drain",
                                    "false");
  verifyLegacyResponderSelection(/*enable_drain_with_goaway=*/true);
}

// Test validation with static expected values.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithStaticValuesSuccess) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "test-node"
            cluster_id_format: "test-cluster"
            tenant_id_format: "test-tenant"
            emit_dynamic_metadata: true)";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "test-node", "test-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with static expected values.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithStaticValuesFailure) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "expected-node"
            cluster_id_format: "expected-cluster"
            tenant_id_format: "expected-tenant")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "wrong-node", "wrong-cluster", "wrong-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with only node_id validation.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationOnlyNodeId) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "expected-node")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Success: node_id matches, cluster_id ignored.
  std::string http_request_pass = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "expected-node", "any-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client1->write(http_request_pass));
  tcp_client1->waitForData("HTTP/1.1 200 OK");
  tcp_client1->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Failure: node_id doesn't match.
  std::string http_request_fail = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "wrong-node", "any-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client2->write(http_request_fail);
  tcp_client2->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client2->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with only cluster_id validation.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationOnlyClusterId) {
  const std::string validation_config = R"(
          validation:
            cluster_id_format: "expected-cluster")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Success: cluster_id matches, node_id ignored.
  std::string http_request_pass = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "any-node", "expected-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client1->write(http_request_pass));
  tcp_client1->waitForData("HTTP/1.1 200 OK");
  tcp_client1->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Failure: cluster_id doesn't match.
  std::string http_request_fail = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "any-node", "wrong-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client2->write(http_request_fail);
  tcp_client2->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client2->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with only tenant_id validation.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationOnlyTenantId) {
  const std::string validation_config = R"(
          validation:
            tenant_id_format: "expected-tenant")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Success: tenant_id matches, node_id and cluster_id ignored.
  std::string http_request_pass = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "any-node", "any-cluster", "expected-tenant");

  IntegrationTcpClientPtr tcp_client1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client1->write(http_request_pass));
  tcp_client1->waitForData("HTTP/1.1 200 OK");
  tcp_client1->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Failure: tenant_id doesn't match.
  std::string http_request_fail = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "any-node", "any-cluster", "wrong-tenant");

  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client2->write(http_request_fail);
  tcp_client2->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client2->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with empty format strings. In this case validation is skipped.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithEmptyFormatters) {
  const std::string validation_config = R"(
          validation:
            node_id_format: ""
            cluster_id_format: ""
            tenant_id_format: "")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Should succeed since no validation is configured.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "any-node", "any-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with dynamic metadata emission.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithDynamicMetadataEmission) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "test-node"
            cluster_id_format: "test-cluster"
            emit_dynamic_metadata: true
            dynamic_metadata_namespace: "envoy.test.reverse_tunnel")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "test-node", "test-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with multiple formatters in format string.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithComplexFormatString) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "prefix-%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT%-suffix"
            emit_dynamic_metadata: false)";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // This should fail since node_id won't match the complex format string.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "simple-node", "test-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  // Ensure the validation_failed counter is updated.
  test_server_->waitForCounterExists("reverse_tunnel.handshake.validation_failed");
  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation passes when formatter returns empty and actual value is empty.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithBothValuesMatching) {
  const std::string validation_config = R"(
          validation:
            node_id_format: "match-node"
            cluster_id_format: "match-cluster")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "match-node", "match-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with FILTER_STATE formatter.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithFilterStateSuccess) {
  // Set up filter state with expected values.
  addSetFilterStateFilter("", "", ""); // Clear defaults.

  // Add filter state for expected values that the validator will check against.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    const std::string set_filter_state = R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "validated-node"
  - object_key: expected_cluster_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "validated-cluster"
)EOF";

    envoy::config::listener::v3::Filter filter;
    TestUtility::loadFromYaml(set_filter_state, filter);
    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use FILTER_STATE formatters with PLAIN specifier to get raw strings.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%FILTER_STATE(expected_node_id:PLAIN)%"
            cluster_id_format: "%FILTER_STATE(expected_cluster_id:PLAIN)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with headers matching filter state values.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "validated-node", "validated-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with FILTER_STATE formatter.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithFilterStateFailure) {
  // Set up filter state with expected values.
  addSetFilterStateFilter("", "", ""); // Clear defaults.

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    const std::string set_filter_state = R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "validated-node"
  - object_key: expected_cluster_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "validated-cluster"
)EOF";

    envoy::config::listener::v3::Filter filter;
    TestUtility::loadFromYaml(set_filter_state, filter);
    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use FILTER_STATE formatters with PLAIN specifier to get raw strings.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%FILTER_STATE(expected_node_id:PLAIN)%"
            cluster_id_format: "%FILTER_STATE(expected_cluster_id:PLAIN)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with headers NOT matching filter state values.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "wrong-node", "wrong-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Helper network filter to set dynamic metadata for testing.
class MetadataSetterFilter : public Network::ReadFilter {
public:
  explicit MetadataSetterFilter(const std::string& namespace_key,
                                const std::map<std::string, std::string>& metadata_values)
      : namespace_key_(namespace_key), metadata_values_(metadata_values) {}

  Network::FilterStatus onData(Buffer::Instance&, bool) override {
    return Network::FilterStatus::Continue;
  }

  Network::FilterStatus onNewConnection() override {
    // Set dynamic metadata.
    if (!metadata_values_.empty()) {
      Protobuf::Struct metadata_struct;
      auto& fields = *metadata_struct.mutable_fields();

      for (const auto& [key, value] : metadata_values_) {
        fields[key].set_string_value(value);
      }

      read_callbacks_->connection().streamInfo().setDynamicMetadata(namespace_key_,
                                                                    metadata_struct);
    }

    return Network::FilterStatus::Continue;
  }

  void initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) override {
    read_callbacks_ = &callbacks;
  }

private:
  Network::ReadFilterCallbacks* read_callbacks_{};
  const std::string namespace_key_;
  const std::map<std::string, std::string> metadata_values_;
};

// Config factory for MetadataSetterFilter.
class MetadataSetterFilterConfig : public Server::Configuration::NamedNetworkFilterConfigFactory {
public:
  std::string name() const override { return "envoy.test.metadata_setter"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  absl::StatusOr<Network::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message& proto,
                               Server::Configuration::FactoryContext&) override {
    const auto& config = Protobuf::DynamicCastMessage<Protobuf::Struct>(proto);

    // Extract namespace and metadata from config.
    std::string namespace_key = "envoy.test.reverse_tunnel";
    std::map<std::string, std::string> metadata_values;

    if (config.fields().contains("namespace")) {
      namespace_key = config.fields().at("namespace").string_value();
    }

    if (config.fields().contains("metadata")) {
      const auto& metadata_struct = config.fields().at("metadata").struct_value();
      for (const auto& [key, value] : metadata_struct.fields()) {
        metadata_values[key] = value.string_value();
      }
    }

    return [namespace_key, metadata_values](Network::FilterManager& filter_manager) {
      filter_manager.addReadFilter(
          std::make_shared<MetadataSetterFilter>(namespace_key, metadata_values));
    };
  }
};

// Register the metadata setter filter factory.
static Registry::RegisterFactory<MetadataSetterFilterConfig,
                                 Server::Configuration::NamedNetworkFilterConfigFactory>
    register_metadata_setter_;

// Test validation with DYNAMIC_METADATA formatter.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithDynamicMetadataSuccess) {
  // Add metadata setter filter to populate dynamic metadata.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Create the Protobuf::Struct config programmatically.
    Protobuf::Struct filter_config;
    (*filter_config.mutable_fields())["namespace"].set_string_value("envoy.test.reverse_tunnel");

    auto* metadata_struct = (*filter_config.mutable_fields())["metadata"].mutable_struct_value();
    (*metadata_struct->mutable_fields())["expected_node_id"].set_string_value(
        "meta-validated-node");
    (*metadata_struct->mutable_fields())["expected_cluster_id"].set_string_value(
        "meta-validated-cluster");

    envoy::config::listener::v3::Filter filter;
    filter.set_name("envoy.test.metadata_setter");
    std::ignore = filter.mutable_typed_config()->PackFrom(filter_config);

    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use DYNAMIC_METADATA formatters.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_node_id)%"
            cluster_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_cluster_id)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with headers matching dynamic metadata values.
  std::string http_request =
      createHttpRequestWithRtHeaders("GET", "/reverse_connections/request", "meta-validated-node",
                                     "meta-validated-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with DYNAMIC_METADATA formatter.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithDynamicMetadataFailure) {
  // Add metadata setter filter to populate dynamic metadata.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Create the Protobuf::Struct config programmatically.
    Protobuf::Struct filter_config;
    (*filter_config.mutable_fields())["namespace"].set_string_value("envoy.test.reverse_tunnel");

    auto* metadata_struct = (*filter_config.mutable_fields())["metadata"].mutable_struct_value();
    (*metadata_struct->mutable_fields())["expected_node_id"].set_string_value(
        "meta-validated-node");
    (*metadata_struct->mutable_fields())["expected_cluster_id"].set_string_value(
        "meta-validated-cluster");

    envoy::config::listener::v3::Filter filter;
    filter.set_name("envoy.test.metadata_setter");
    std::ignore = filter.mutable_typed_config()->PackFrom(filter_config);

    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use DYNAMIC_METADATA formatters.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_node_id)%"
            cluster_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_cluster_id)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with headers NOT matching dynamic metadata values.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "wrong-node", "wrong-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with mixed FILTER_STATE and DYNAMIC_METADATA formatters.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithMixedFormattersSuccess) {
  // Set up filter state for node_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    const std::string set_filter_state = R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "fs-node"
)EOF";

    envoy::config::listener::v3::Filter filter;
    TestUtility::loadFromYaml(set_filter_state, filter);
    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Add metadata setter filter for cluster_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Create the Protobuf::Struct config programmatically.
    Protobuf::Struct filter_config;
    (*filter_config.mutable_fields())["namespace"].set_string_value("envoy.test.reverse_tunnel");

    auto* metadata_struct = (*filter_config.mutable_fields())["metadata"].mutable_struct_value();
    (*metadata_struct->mutable_fields())["expected_cluster_id"].set_string_value("dm-cluster");

    envoy::config::listener::v3::Filter filter;
    filter.set_name("envoy.test.metadata_setter");
    std::ignore = filter.mutable_typed_config()->PackFrom(filter_config);

    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    ASSERT_GT(listener->filter_chains_size(), 0);

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use both FILTER_STATE and DYNAMIC_METADATA formatters.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%FILTER_STATE(expected_node_id:PLAIN)%"
            cluster_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_cluster_id)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with headers matching both filter state and dynamic metadata values.
  std::string http_request = createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                            "fs-node", "dm-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test validation with mixed formatters.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithMixedFormattersNodeFailure) {
  // Set up filter state for node_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    const std::string set_filter_state = R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "fs-node"
)EOF";

    envoy::config::listener::v3::Filter filter;
    TestUtility::loadFromYaml(set_filter_state, filter);
    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Add metadata setter filter for cluster_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Create the Protobuf::Struct config programmatically.
    Protobuf::Struct filter_config;
    (*filter_config.mutable_fields())["namespace"].set_string_value("envoy.test.reverse_tunnel");

    auto* metadata_struct = (*filter_config.mutable_fields())["metadata"].mutable_struct_value();
    (*metadata_struct->mutable_fields())["expected_cluster_id"].set_string_value("dm-cluster");

    envoy::config::listener::v3::Filter filter;
    filter.set_name("envoy.test.metadata_setter");
    std::ignore = filter.mutable_typed_config()->PackFrom(filter_config);

    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    ASSERT_GT(listener->filter_chains_size(), 0);

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use both FILTER_STATE and DYNAMIC_METADATA formatters.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%FILTER_STATE(expected_node_id:PLAIN)%"
            cluster_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_cluster_id)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with wrong node_id but correct cluster_id. It should fail.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "wrong-node", "dm-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test validation with mixed formatters.
TEST_P(ReverseTunnelFilterIntegrationTest, ValidationWithMixedFormattersClusterFailure) {
  // Set up filter state for node_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    const std::string set_filter_state = R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "fs-node"
)EOF";

    envoy::config::listener::v3::Filter filter;
    TestUtility::loadFromYaml(set_filter_state, filter);
    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    if (listener->filter_chains_size() == 0) {
      listener->add_filter_chains();
    } else {
      listener->mutable_filter_chains(0)->clear_filters();
    }

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Add metadata setter filter for cluster_id.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Create the Protobuf::Struct config programmatically.
    Protobuf::Struct filter_config;
    (*filter_config.mutable_fields())["namespace"].set_string_value("envoy.test.reverse_tunnel");

    auto* metadata_struct = (*filter_config.mutable_fields())["metadata"].mutable_struct_value();
    (*metadata_struct->mutable_fields())["expected_cluster_id"].set_string_value("dm-cluster");

    envoy::config::listener::v3::Filter filter;
    filter.set_name("envoy.test.metadata_setter");
    std::ignore = filter.mutable_typed_config()->PackFrom(filter_config);

    ASSERT_GT(bootstrap.mutable_static_resources()->listeners_size(), 0);
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    ASSERT_GT(listener->filter_chains_size(), 0);

    listener->mutable_filter_chains(0)->add_filters()->Swap(&filter);
  });

  // Configure validation to use both FILTER_STATE and DYNAMIC_METADATA formatters.
  const std::string validation_config = R"(
          validation:
            node_id_format: "%FILTER_STATE(expected_node_id:PLAIN)%"
            cluster_id_format: "%DYNAMIC_METADATA(envoy.test.reverse_tunnel:expected_cluster_id)%")";

  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", validation_config);
  initialize();

  // Send request with correct node_id but wrong cluster_id. It should fail.
  std::string http_request = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "fs-node", "wrong-cluster", "test-tenant");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  (void)tcp_client->write(http_request);
  tcp_client->waitForData("HTTP/1.1 403 Forbidden");
  tcp_client->waitForDisconnect();

  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Ge(1));
}

// Test end-to-end tenant isolation flow.
TEST_P(ReverseTunnelFilterIntegrationTest, IntegrationTenantIsolationEndToEnd) {
  // Override bootstrap extension to enable tenant isolation.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
        envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
            UpstreamReverseConnectionSocketInterface config;
        std::ignore = extension.typed_config().UnpackTo(&config);
        config.mutable_enable_tenant_isolation()->set_value(true);
        std::ignore = extension.mutable_typed_config()->PackFrom(config);
        break;
      }
    }
    // Add reverse connection cluster with tenant_id_format.
    envoy::config::cluster::v3::Cluster cluster;
    TestUtility::loadFromYaml(R"EOF(
name: reverse_connection_cluster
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
)EOF",
                              cluster);
    bootstrap.mutable_static_resources()->add_clusters()->CopyFrom(cluster);
  });

  addReverseTunnelFilter();
  initialize();

  test_server_->waitUntilListenersReady();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));

  std::string http_request = createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                            "node1", "cluster1", "tenant1");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write(http_request));
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));
}

// Test multiple tenants are isolated correctly.
TEST_P(ReverseTunnelFilterIntegrationTest, IntegrationTenantIsolationMultipleTenants) {
  // Override bootstrap extension to enable tenant isolation.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
        envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
            UpstreamReverseConnectionSocketInterface config;
        std::ignore = extension.typed_config().UnpackTo(&config);
        config.mutable_enable_tenant_isolation()->set_value(true);
        std::ignore = extension.mutable_typed_config()->PackFrom(config);
        break;
      }
    }
    // Add reverse connection cluster with tenant_id_format.
    envoy::config::cluster::v3::Cluster cluster;
    TestUtility::loadFromYaml(R"EOF(
name: reverse_connection_cluster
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
)EOF",
                              cluster);
    bootstrap.mutable_static_resources()->add_clusters()->CopyFrom(cluster);
  });

  addReverseTunnelFilter();
  initialize();

  test_server_->waitUntilListenersReady();
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(1));

  std::string http_request_tenant_a = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "node-a", "cluster-a", "tenant-a");

  IntegrationTcpClientPtr tcp_client_a = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client_a->write(http_request_tenant_a));
  tcp_client_a->waitForData("HTTP/1.1 200 OK");
  tcp_client_a->close();

  std::string http_request_tenant_b = createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "node-b", "cluster-b", "tenant-b");

  IntegrationTcpClientPtr tcp_client_b = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client_b->write(http_request_tenant_b));
  tcp_client_b->waitForData("HTTP/1.1 200 OK");
  tcp_client_b->close();

  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(2));
}

// Test startup validation fails when tenant isolation enabled but tenant_id_format missing.
TEST_P(ReverseTunnelFilterIntegrationTest, IntegrationTenantIsolationStartupValidation) {
  // Override bootstrap extension to enable tenant isolation.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
        envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
            UpstreamReverseConnectionSocketInterface config;
        std::ignore = extension.typed_config().UnpackTo(&config);
        config.mutable_enable_tenant_isolation()->set_value(true);
        std::ignore = extension.mutable_typed_config()->PackFrom(config);
        break;
      }
    }
    // Add reverse connection cluster WITHOUT tenant_id_format - should fail at startup.
    envoy::config::cluster::v3::Cluster cluster;
    TestUtility::loadFromYaml(R"EOF(
name: reverse_connection_cluster
connect_timeout: 0.25s
lb_policy: CLUSTER_PROVIDED
cleanup_interval: 1s
cluster_type:
  name: envoy.clusters.reverse_connection
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
    cleanup_interval: 10s
    host_id_format: "%REQ(x-node-id)%"
)EOF",
                              cluster);
    bootstrap.mutable_static_resources()->add_clusters()->CopyFrom(cluster);
  });

  addReverseTunnelFilter();
  // Should fail to start with validation error.
  EXPECT_DEATH(initialize(), "tenant_id_format must be configured");
}

// With max_connections_per_node set, accepting beyond the per-node cap is rejected while other
// nodes remain unaffected. The integration test server runs a single worker (concurrency_ == 1),
// so the per-worker count is deterministic.
TEST_P(ReverseTunnelFilterIntegrationTest, ConnectionLimitRejectsBeyondCap) {
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", "",
                         /*max_connections_per_node=*/1);
  initialize();

  // First connection for the capped node is accepted and registered (count -> 1).
  std::string req1 = createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                    "capped-node", "test-cluster", "test-tenant");
  IntegrationTcpClientPtr client1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client1->write(req1));
  client1->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // Second connection for the same node exceeds the cap (1 is not < 1) -> rejected with 429.
  std::string req2 = createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                    "capped-node", "test-cluster", "test-tenant");
  IntegrationTcpClientPtr client2 = makeTcpConnection(lookupPort("listener_0"));
  (void)client2->write(req2);
  client2->waitForData("HTTP/1.1 429 Too Many Requests");
  client2->waitForDisconnect();
  test_server_->waitForCounter("reverse_tunnel.handshake.rejected", Ge(1));
  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Eq(0));

  // A different node has its own independent count and is still accepted.
  std::string req3 = createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                    "other-node", "test-cluster", "test-tenant");
  IntegrationTcpClientPtr client3 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client3->write(req3));
  client3->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(2));

  client1->close();
  client3->close();
}

// Connections at or below the per-node cap are all accepted.
TEST_P(ReverseTunnelFilterIntegrationTest, ConnectionLimitAllowsWithinCap) {
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", "",
                         /*max_connections_per_node=*/2);
  initialize();

  IntegrationTcpClientPtr client1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client1->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "within-node", "test-cluster", "test-tenant")));
  client1->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  IntegrationTcpClientPtr client2 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client2->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "within-node", "test-cluster", "test-tenant")));
  client2->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(2));

  test_server_->waitForCounter("reverse_tunnel.handshake.rejected", Eq(0));
  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Eq(0));

  client1->close();
  client2->close();
}

// With tenant isolation enabled, the per-node cap is scoped per tenant: hitting the cap for one
// tenant on a node does not block a different tenant on the same node.
TEST_P(ReverseTunnelFilterIntegrationTest, ConnectionLimitScopedPerTenant) {
  // Enable tenant isolation on the upstream socket interface and provide a reverse connection
  // cluster with a tenant_id_format (required when tenant isolation is on).
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
      if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
        envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
            UpstreamReverseConnectionSocketInterface config;
        std::ignore = extension.typed_config().UnpackTo(&config);
        config.mutable_enable_tenant_isolation()->set_value(true);
        std::ignore = extension.mutable_typed_config()->PackFrom(config);
        break;
      }
    }
    envoy::config::cluster::v3::Cluster cluster;
    TestUtility::loadFromYaml(R"EOF(
name: reverse_connection_cluster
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
)EOF",
                              cluster);
    bootstrap.mutable_static_resources()->add_clusters()->CopyFrom(cluster);
  });

  // Cap of 1 connection per node, scoped per tenant under tenant isolation.
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", "",
                         /*max_connections_per_node=*/1);
  initialize();
  test_server_->waitUntilListenersReady();

  // tenant-a brings the (tenant-a, shared-node) scope to the cap.
  IntegrationTcpClientPtr client_a1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client_a1->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "shared-node", "shared-cluster", "tenant-a")));
  client_a1->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(1));

  // A second tenant-a connection for the same node exceeds tenant-a's cap -> rejected.
  IntegrationTcpClientPtr client_a2 = makeTcpConnection(lookupPort("listener_0"));
  (void)client_a2->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "shared-node", "shared-cluster", "tenant-a"));
  client_a2->waitForData("HTTP/1.1 429 Too Many Requests");
  client_a2->waitForDisconnect();
  test_server_->waitForCounter("reverse_tunnel.handshake.rejected", Ge(1));
  test_server_->waitForCounter("reverse_tunnel.handshake.validation_failed", Eq(0));

  // tenant-b on the same node is an independent scope -> accepted.
  IntegrationTcpClientPtr client_b1 = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(client_b1->write(createHttpRequestWithRtHeaders(
      "GET", "/reverse_connections/request", "shared-node", "shared-cluster", "tenant-b")));
  client_b1->waitForData("HTTP/1.1 200 OK");
  test_server_->waitForCounter("reverse_tunnel.handshake.accepted", Ge(2));

  client_a1->close();
  client_b1->close();
}

// Inline JWT handshake authentication (jwt_validator), end to end.

std::string makeJwtHandshakeRequest(absl::string_view authorization) {
  std::string req = "GET /reverse_connections/request HTTP/1.1\r\n";
  req += "Host: localhost\r\n";
  req += "x-envoy-reverse-tunnel-node-id: n\r\n";
  req += "x-envoy-reverse-tunnel-cluster-id: c\r\n";
  req += "x-envoy-reverse-tunnel-tenant-id: t\r\n";
  if (!authorization.empty()) {
    req += "authorization: " + std::string(authorization) + "\r\n";
  }
  req += "Content-Length: 0\r\n\r\n";
  return req;
}

// A valid token verified against an inline JWKS completes the handshake (200).
TEST_P(ReverseTunnelFilterIntegrationTest, JwtLocalJwksValidTokenAccepted) {
  const std::string jwt_config = fmt::format(R"(
          jwt_validator:
            issuer: "{}"
            local_jwks:
              inline_string: '{}')",
                                             kIssuer, kTestJwks);
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", jwt_config);
  initialize();

  const std::string request = makeJwtHandshakeRequest(absl::StrCat("Bearer ", kGoodToken));
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(request)) {
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

// A missing token is rejected with 401 before the socket is registered.
TEST_P(ReverseTunnelFilterIntegrationTest, JwtLocalJwksMissingTokenRejected) {
  const std::string jwt_config = fmt::format(R"(
          jwt_validator:
            issuer: "{}"
            local_jwks:
              inline_string: '{}')",
                                             kIssuer, kTestJwks);
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", jwt_config);
  initialize();

  const std::string request = makeJwtHandshakeRequest(/*authorization=*/"");
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(request)) {
    tcp_client->waitForData("HTTP/1.1 401 Unauthorized");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 401 Unauthorized");
  tcp_client->close();
}

// With remote_jwks pointing at an unreachable cluster the JWKS is never fetched, so even a valid
// token is rejected and the socket is not registered. fast_listener keeps listener activation from
// blocking on the fetch.
TEST_P(ReverseTunnelFilterIntegrationTest, JwtRemoteJwksUnavailableRejectsValidToken) {
  const std::string loopback = Network::Test::getLoopbackAddressString(GetParam());
  config_helper_.addConfigModifier([loopback](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->set_name("jwks_cluster");
    cluster->set_type(envoy::config::cluster::v3::Cluster::STATIC);
    cluster->mutable_connect_timeout()->set_seconds(1);
    auto* la = cluster->mutable_load_assignment();
    la->set_cluster_name("jwks_cluster");
    auto* addr = la->add_endpoints()
                     ->add_lb_endpoints()
                     ->mutable_endpoint()
                     ->mutable_address()
                     ->mutable_socket_address();
    // Unreachable: a closed port on loopback so the fetch fails and no keys are ever cached.
    addr->set_address(loopback);
    addr->set_port_value(1);
  });
  const std::string jwt_config = fmt::format(R"(
          jwt_validator:
            issuer: "{}"
            remote_jwks:
              http_uri:
                uri: "https://jwks.example.com/keys"
                cluster: "jwks_cluster"
                timeout: 1s
              async_fetch:
                fast_listener: true)",
                                             kIssuer);
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", jwt_config);
  initialize();

  // Assert the fetch actually failed before driving the handshake, so this exercises the
  // fetch-failure path rather than merely the not-yet-fetched path.
  test_server_->waitForCounter("reverse_tunnel.handshake.jwt_jwks_fetch_failed", Ge(1));

  const std::string request = makeJwtHandshakeRequest(absl::StrCat("Bearer ", kGoodToken));
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(request)) {
    tcp_client->waitForData("HTTP/1.1 401 Unauthorized");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 401 Unauthorized");
  tcp_client->close();
}

// Serves the remote JWKS from a fake upstream so the full remote_jwks flow (fetch -> cache ->
// verify) runs end to end. Modeled on jwt_authn's RemoteJwksIntegrationTest.
class ReverseTunnelJwtRemoteIntegrationTest : public ReverseTunnelFilterIntegrationTest {
public:
  void createUpstreams() override {
    ReverseTunnelFilterIntegrationTest::createUpstreams();
    // fake_upstreams_[1] serves the JWKS; jwks_cluster is wired to it in the test below.
    addFakeUpstream(Http::CodecType::HTTP1);
  }

  void waitForJwksResponse(const std::string& status, const std::string& jwks_body) {
    AssertionResult result =
        fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_jwks_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_jwks_connection_->waitForNewStream(*dispatcher_, jwks_request_);
    RELEASE_ASSERT(result, result.message());
    result = jwks_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());
    Http::TestResponseHeaderMapImpl response_headers{{":status", status}};
    jwks_request_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl response_data(jwks_body);
    jwks_request_->encodeData(response_data, true);
  }

  FakeHttpConnectionPtr fake_jwks_connection_;
  FakeStreamPtr jwks_request_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseTunnelJwtRemoteIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// End to end: the JWKS is fetched from a live (fake) upstream, cached, and used to verify the
// handshake token, which is accepted (200).
TEST_P(ReverseTunnelJwtRemoteIntegrationTest, ValidTokenAcceptedAfterFetch) {
  // Wire jwks_cluster to the JWKS fake upstream by cloning the default cluster (port
  // auto-assigned).
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* jwks_cluster = bootstrap.mutable_static_resources()->add_clusters();
    jwks_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    jwks_cluster->set_name("jwks_cluster");
  });
  const std::string jwt_config = fmt::format(R"(
          jwt_validator:
            issuer: "{}"
            remote_jwks:
              http_uri:
                uri: "https://jwks.example.com/keys"
                cluster: "jwks_cluster"
                timeout: 5s
              async_fetch:
                fast_listener: true)",
                                             kIssuer);
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", jwt_config);
  initialize();

  // The background fetch (kicked at listener init) reaches the fake upstream; serve the JWKS and
  // wait for it to be cached before driving the handshake.
  waitForJwksResponse("200", std::string(kTestJwks));
  test_server_->waitForCounter("reverse_tunnel.handshake.jwt_jwks_fetch_success", Ge(1));

  const std::string request = makeJwtHandshakeRequest(absl::StrCat("Bearer ", kGoodToken));
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(request)) {
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

// Without async_fetch the listener waits for the first fetch (init target). Serve the JWKS during
// init so the listener comes up, then a valid token is accepted.
TEST_P(ReverseTunnelJwtRemoteIntegrationTest, InitTargetBlocksUntilFetched) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* jwks_cluster = bootstrap.mutable_static_resources()->add_clusters();
    jwks_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    jwks_cluster->set_name("jwks_cluster");
  });
  const std::string jwt_config = fmt::format(R"(
          jwt_validator:
            issuer: "{}"
            remote_jwks:
              http_uri:
                uri: "https://jwks.example.com/keys"
                cluster: "jwks_cluster"
                timeout: 5s)",
                                             kIssuer);
  addReverseTunnelFilter(false, "/reverse_connections/request", "GET", jwt_config);
  // Listener init blocks on the fetch, so serve the JWKS from within initialize().
  on_server_init_function_ = [this]() { waitForJwksResponse("200", std::string(kTestJwks)); };
  initialize();

  const std::string request = makeJwtHandshakeRequest(absl::StrCat("Bearer ", kGoodToken));
  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  if (!tcp_client->write(request)) {
    tcp_client->waitForData("HTTP/1.1 200 OK");
    return;
  }
  tcp_client->waitForData("HTTP/1.1 200 OK");
  tcp_client->close();
}

// --- Onboarding ---

// A responder whose reverse tunnel listener onboards each tunnel into reverse_connection_cluster
// at its first answered RPING echo. Each test drives the initiator side by hand on a raw TCP
// client, so it decides when to echo and when to speak HTTP/2.
struct OnboardingOptions {
  std::string node_id_format{"%FILTER_STATE(expected_node_id:PLAIN)%"};
  uint32_t min_idle_per_worker{0};
  std::string enabled_runtime_key{"reverse_tunnel.onboarding_enabled"};
  // Adds a copy of the onboarding listener under another name and stats prefix.
  bool second_listener{false};
  // Adds a second filter chain, matched only on port 1, that onboards into the same cluster.
  bool second_chain_same_cluster{false};
  // Adds a second filter chain, matched only on port 1, that onboards into another reverse
  // connection cluster.
  bool sibling_chain{false};
  // Turns tenant isolation on and binds the tenant to a PROXY protocol TLV the listener reads.
  bool tenant_isolation{false};
};

class ReverseTunnelOnboardingIntegrationTest : public Event::TestUsingSimulatedTime,
                                               public ReverseTunnelFilterIntegrationTest {
protected:
  void initializeOnboarding(const OnboardingOptions& options = {}) {
    const std::string loopback = Network::Test::getLoopbackAddressString(GetParam());
    config_helper_.addConfigModifier([options, loopback](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
      if (listener->filter_chains_size() == 0) {
        listener->add_filter_chains();
      }
      listener->mutable_filter_chains(0)->clear_filters();
      TestUtility::loadFromYaml(R"EOF(
name: envoy.filters.network.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.set_filter_state.v3.Config
  on_new_connection:
  - object_key: expected_node_id
    factory_key: envoy.string
    format_string:
      text_format_source:
        inline_string: "node-1"
)EOF",
                                *listener->mutable_filter_chains(0)->add_filters());
      const std::string enabled = options.enabled_runtime_key.empty()
                                      ? ""
                                      : fmt::format(R"EOF(
    enabled:
      default_value: true
      runtime_key: "{}")EOF",
                                                    options.enabled_runtime_key);
      TestUtility::loadFromYaml(fmt::format(R"EOF(
name: envoy.filters.network.reverse_tunnel
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.reverse_tunnel.v3.ReverseTunnel
  ping_interval: 1s
  validation:
    node_id_format: "{}"
  onboarding:
    responder_cluster: reverse_connection_cluster
    min_idle_per_worker: {}{}
)EOF",
                                            options.node_id_format, options.min_idle_per_worker,
                                            enabled),
                                *listener->mutable_filter_chains(0)->add_filters());

      TestUtility::loadFromYaml(fmt::format(R"EOF(
name: connect_listener
address:
  socket_address:
    address: "{}"
    port_value: 0
filter_chains:
- filters:
  - name: envoy.filters.network.http_connection_manager
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
      stat_prefix: connect_ingress
      route_config:
        name: route
        virtual_hosts:
        - name: backend
          domains: ["*"]
          routes:
          - match: {{prefix: "/"}}
            route: {{cluster: reverse_connection_cluster, timeout: 0s}}
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
)EOF",
                                            loopback),
                                *bootstrap.mutable_static_resources()->add_listeners());
      TestUtility::loadFromYaml(R"EOF(
name: reverse_connection_cluster
connect_timeout: 1s
lb_policy: CLUSTER_PROVIDED
circuit_breakers:
  thresholds:
  - priority: DEFAULT
    max_connections: 100
  per_host_thresholds:
  - priority: DEFAULT
    max_connections: 4
cluster_type:
  name: envoy.clusters.reverse_connection
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
    host_id_format: "%REQ(x-tunnel-id)%"
    onboarding: true
typed_extension_protocol_options:
  envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
    "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
    common_http_protocol_options:
      idle_timeout: 0s
    explicit_http_config:
      http2_protocol_options:
        connection_keepalive:
          interval: 4s
          interval_jitter: {value: 0}
          timeout: 12s
)EOF",
                                *bootstrap.mutable_static_resources()->add_clusters());
      if (options.tenant_isolation) {
        for (auto& extension : *bootstrap.mutable_bootstrap_extensions()) {
          if (extension.name() == "envoy.bootstrap.reverse_tunnel.upstream_socket_interface") {
            envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
                UpstreamReverseConnectionSocketInterface config;
            ASSERT_TRUE(extension.typed_config().UnpackTo(&config));
            config.mutable_enable_tenant_isolation()->set_value(true);
            ASSERT_TRUE(extension.mutable_typed_config()->PackFrom(config));
          }
        }
        auto* tunnel_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        TestUtility::loadFromYaml(R"EOF(
name: envoy.filters.listener.proxy_protocol
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.listener.proxy_protocol.v3.ProxyProtocol
  rules:
  - tlv_type: 235
    on_tlv_present:
      key: tenant
      metadata_namespace: envoy.test.tunnel
)EOF",
                                  *tunnel_listener->add_listener_filters());
        auto* filter = tunnel_listener->mutable_filter_chains(0)->mutable_filters(1);
        envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
        ASSERT_TRUE(filter->typed_config().UnpackTo(&rt_config));
        rt_config.mutable_validation()->set_node_id_format("");
        rt_config.mutable_validation()->set_tenant_id_format(
            "%DYNAMIC_METADATA(envoy.test.tunnel:tenant)%");
        ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(rt_config));
        auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(
            bootstrap.static_resources().clusters_size() - 1);
        envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
            cluster_config;
        ASSERT_TRUE(cluster->cluster_type().typed_config().UnpackTo(&cluster_config));
        cluster_config.set_tenant_id_format("%REQ(x-tenant-id)%");
        ASSERT_TRUE(
            cluster->mutable_cluster_type()->mutable_typed_config()->PackFrom(cluster_config));
      }
      if (options.second_chain_same_cluster || options.sibling_chain) {
        auto* tunnel_listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        envoy::config::listener::v3::FilterChain chain = tunnel_listener->filter_chains(0);
        if (options.sibling_chain) {
          auto other_cluster = bootstrap.static_resources().clusters(
              bootstrap.static_resources().clusters_size() - 1);
          other_cluster.set_name("other_reverse_connection_cluster");
          bootstrap.mutable_static_resources()->add_clusters()->Swap(&other_cluster);
          auto* filter = chain.mutable_filters(1);
          envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel rt_config;
          ASSERT_TRUE(filter->typed_config().UnpackTo(&rt_config));
          rt_config.mutable_onboarding()->set_responder_cluster("other_reverse_connection_cluster");
          ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(rt_config));
        }
        chain.mutable_filter_chain_match()->mutable_destination_port()->set_value(1);
        tunnel_listener->add_filter_chains()->Swap(&chain);
      }
      if (options.second_listener) {
        auto second = bootstrap.static_resources().listeners(0);
        second.set_name("second_tunnel_listener");
        second.set_stat_prefix("second_tunnel_listener");
        bootstrap.mutable_static_resources()->add_listeners()->Swap(&second);
      }
    });
    initialize();
    if (options.second_listener) {
      registerTestServerPorts({"listener_0", "connect_listener", "second_tunnel_listener"});
    } else {
      registerTestServerPorts({"listener_0", "connect_listener"});
    }
  }

  // The port an active listener of that name listens on.
  uint32_t listenerPort(const std::string& name) {
    for (const auto& listener : test_server_->server().listenerManager().listeners()) {
      if (listener.get().name() == name) {
        return listener.get().listenSocketFactories()[0]->localAddress()->ip()->port();
      }
    }
    return 0;
  }

  // Completes the handshake of a tunnel of node-1 on the port.
  IntegrationTcpClientPtr openTunnelOn(uint32_t port) {
    auto peer = makeTcpConnection(port);
    EXPECT_TRUE(peer->write(createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                           "node-1", "cluster-1", "tenant-1")));
    EXPECT_TRUE(peer->waitForTcpResponse(HasSubstr("200 OK")));
    peer->clearData();
    waitForCounterInPlace("reverse_tunnel.handshake.accepted", Ge(++tunnels_opened_));
    return peer;
  }

  // Parks a tunnel with the runtime flag off, applies the LDS update, waits out the old version's
  // drain, then shows the tunnel's answered echo meets a stopped config.
  void verifyOnboardingStopsAtDrainEnd(
      const std::function<void(envoy::config::bootstrap::v3::Bootstrap&)>& update,
      const std::string& update_counter) {
    drain_time_ = std::chrono::seconds(1);
    initializeOnboarding();
    // The flag stops onboarding at once, and holds the tunnel parked while the update runs.
    setRuntime("reverse_tunnel.onboarding_enabled", "false");
    auto tunnel = openTunnel();
    awaitRping(*tunnel);
    ASSERT_TRUE(tunnel->write("RPING"));
    waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_disabled", Eq(1));

    ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
    updated_config.addConfigModifier(update);
    updated_config.setLds("1");
    waitForCounterInPlace(update_counter, Eq(1));
    // The update counter and the draining gauge both move before the main thread arms the drain
    // timer, so sync on the main thread before simulated time moves.
    waitForDrainingListeners(1);
    test_server_->waitForWorkerThreads();
    // The next RPING interval also outlasts the 1 s drain, after which the old filter config goes.
    awaitRping(*tunnel);
    waitForDrainingListeners(0);
    test_server_->waitForWorkerThreads();
    setRuntime("reverse_tunnel.onboarding_enabled", "true");
    ASSERT_TRUE(tunnel->write("RPING"));
    waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_stale", Eq(1));
    EXPECT_EQ(0, acceptorCounter("onboarded"));
    tunnel->close();
  }

  // Waits for the draining listener gauge without advancing simulated time.
  void waitForDrainingListeners(uint64_t value) {
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (test_server_->gauge("listener_manager.total_listeners_draining")->value() != value) {
      ASSERT_TRUE(bound.withinBound());
      absl::SleepFor(absl::Milliseconds(5));
    }
  }

  // Completes the handshake of a tunnel of node-1 on a raw client standing in for the initiator.
  IntegrationTcpClientPtr openTunnel() {
    auto peer = makeTcpConnection(lookupPort("listener_0"));
    EXPECT_TRUE(peer->write(createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                           "node-1", "cluster-1", "tenant-1")));
    EXPECT_TRUE(peer->waitForTcpResponse(HasSubstr("200 OK")));
    peer->clearData();
    // The tunnel is registered, and its first RPING armed, before the test moves time.
    waitForCounterInPlace("reverse_tunnel.handshake.accepted", Eq(++tunnels_opened_));
    return peer;
  }

  // Completes the handshake of a tunnel of node-1 of the tenant, which the PROXY protocol header's
  // TLV names, as a trusted hop in front of the listener would.
  IntegrationTcpClientPtr openTenantTunnel(const std::string& tenant) {
    auto peer = makeTcpConnection(lookupPort("listener_0"));
    std::string header("\x0D\x0A\x0D\x0A\x00\x0D\x0A\x51\x55\x49\x54\x0A\x21\x11", 14);
    const uint16_t length = 12 + 3 + tenant.size();
    header.push_back(static_cast<char>(length >> 8));
    header.push_back(static_cast<char>(length & 0xff));
    header.append(std::string("\x7f\x00\x00\x01\x7f\x00\x00\x01\x30\x39\x00\x50", 12));
    header.push_back(static_cast<char>(235));
    header.push_back(static_cast<char>(tenant.size() >> 8));
    header.push_back(static_cast<char>(tenant.size() & 0xff));
    header.append(tenant);
    EXPECT_TRUE(
        peer->write(header + createHttpRequestWithRtHeaders("GET", "/reverse_connections/request",
                                                            "node-1", "cluster-1", tenant)));
    EXPECT_TRUE(peer->waitForTcpResponse(HasSubstr("200 OK")));
    peer->clearData();
    waitForCounterInPlace("reverse_tunnel.handshake.accepted", Eq(++tunnels_opened_));
    return peer;
  }

  // Reads frames from the peer until a HEADERS frame, and returns its stream.
  std::optional<uint32_t> waitForHeaders(IntegrationTcpClient& peer) {
    using Http2Frame = Http::Http2::Http2Frame;
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    do {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
      while (peer.data().size() >= Http2Frame::HeaderSize) {
        Http2Frame frame;
        frame.setHeader(absl::string_view(peer.data()).substr(0, Http2Frame::HeaderSize));
        const size_t frame_size = Http2Frame::HeaderSize + frame.payloadSize();
        if (peer.data().size() < frame_size) {
          break;
        }
        peer.clearData(frame_size);
        if (frame.type() == Http2Frame::Type::Headers) {
          return frame.streamId();
        }
      }
    } while (bound.withinBound());
    return std::nullopt;
  }

  // Whether a HEADERS frame arrives on the peer within the bound.
  bool waitForHeadersWithin(IntegrationTcpClient& peer, std::chrono::milliseconds bound_ms) {
    using Http2Frame = Http::Http2::Http2Frame;
    Event::TestTimeSystem::RealTimeBound bound(bound_ms);
    do {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
      while (peer.data().size() >= Http2Frame::HeaderSize) {
        Http2Frame frame;
        frame.setHeader(absl::string_view(peer.data()).substr(0, Http2Frame::HeaderSize));
        const size_t frame_size = Http2Frame::HeaderSize + frame.payloadSize();
        if (peer.data().size() < frame_size) {
          break;
        }
        peer.clearData(frame_size);
        if (frame.type() == Http2Frame::Type::Headers) {
          return true;
        }
      }
    } while (bound.withinBound());
    return false;
  }

  // Sends a request for node-1 of the tenant, has peer answer it and waits for the answer.
  void requestThrough(IntegrationTcpClient& peer, const std::string& tenant) {
    using Http2Frame = Http::Http2::Http2Frame;
    auto client = makeTcpConnection(lookupPort("connect_listener"));
    ASSERT_TRUE(
        client->write(absl::StrCat("GET /data HTTP/1.1\r\nHost: backend\r\n",
                                   "x-tunnel-id: node-1\r\nx-tenant-id: ", tenant, "\r\n\r\n")));
    const auto stream = waitForHeaders(peer);
    ASSERT_TRUE(stream.has_value());
    ASSERT_TRUE(peer.write(absl::StrCat(std::string(Http2Frame::makeHeadersFrameWithStatus(
                                            "200", *stream, Http2Frame::HeadersFlags::EndHeaders)),
                                        std::string(Http2Frame::makeDataFrame(
                                            *stream, tenant, Http2Frame::DataFlags::EndStream)))));
    ASSERT_TRUE(client->waitForTcpResponse(HasSubstr(tenant)));
    client->close();
  }

  uint64_t tunnels_opened_{0};

  // Advances past one jittered RPING interval and waits for the responder's RPING.
  void awaitRping(IntegrationTcpClient& peer) {
    timeSystem().advanceTimeWait(std::chrono::milliseconds(1200));
    ASSERT_TRUE(peer.waitForTcpResponse(HasSubstr("RPING")));
    peer.clearData();
  }

  void setRuntime(absl::string_view key, absl::string_view value) {
    auto response = IntegrationUtil::makeSingleRequest(
        lookupPort("admin"), "POST", absl::StrCat("/runtime_modify?", key, "=", value), "",
        Http::CodecType::HTTP1, GetParam());
    ASSERT_TRUE(response->complete());
    ASSERT_EQ("200", response->headers().getStatusValue());
  }

  // Waits for a counter without advancing simulated time, so an echo the worker has not read yet
  // still answers its RPING inside the deadline.
  void waitForCounterInPlace(const std::string& name, testing::Matcher<uint64_t> matcher) {
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    const auto value = [&]() {
      auto counter = test_server_->counter(name);
      return counter == nullptr ? 0 : counter->value();
    };
    while (!matcher.Matches(value())) {
      ASSERT_TRUE(bound.withinBound()) << name << " is " << value();
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
      absl::SleepFor(absl::Milliseconds(5));
    }
  }

  uint64_t acceptorCounter(absl::string_view name) {
    auto counter = test_server_->counter(absl::StrCat("reverse_tunnel_acceptor.", name));
    return counter == nullptr ? 0 : counter->value();
  }

  // Serves HTTP/2 on an onboarded tunnel, as an initiator's HTTP connection manager does.
  static void acceptHttp2Session(IntegrationTcpClient& peer) {
    using Http2Frame = Http::Http2::Http2Frame;
    ASSERT_TRUE(peer.waitForTcpResponse(testing::StartsWith(Http2Frame::Preamble)));
    peer.clearData(sizeof(Http2Frame::Preamble) - 1);
    ASSERT_TRUE(peer.write(absl::StrCat(
        std::string(Http2Frame::makeEmptySettingsFrame()),
        std::string(Http2Frame::makeEmptySettingsFrame(Http2Frame::SettingsFlags::Ack)))));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReverseTunnelOnboardingIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// A tunnel onboards only at an echo that answers the responder's RPING, and the responder writes
// no RPING on it after, while a tunnel the floor keeps parked keeps getting RPING.
TEST_P(ReverseTunnelOnboardingIntegrationTest, OnboardsOnlyAtAnAnsweredEchoAndWritesNoRpingAfter) {
  initializeOnboarding({.min_idle_per_worker = 1});
  auto first = openTunnel();
  auto second = openTunnel();

  // An RPING the responder did not ask for never onboards.
  ASSERT_TRUE(first->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.unsolicited_rping", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarded"));

  // Both tunnels get their first RPING, and each echo below answers it inside its deadline.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(1200));
  ASSERT_TRUE(first->waitForTcpResponse(HasSubstr("RPING")));
  first->clearData();
  ASSERT_TRUE(second->waitForTcpResponse(HasSubstr("RPING")));
  second->clearData();
  ASSERT_TRUE(first->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  // The other tunnel is the node's last parked one, which the floor of one keeps parked.
  ASSERT_TRUE(second->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_reserved", Eq(1));
  EXPECT_EQ(1,
            test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_total")->value());

  // Over four more RPING intervals the parked tunnel gets RPING and the onboarded one none. The
  // pooled connection's first frames go out with its first keepalive PING, 4 s after onboarding.
  for (int i = 0; i < 4; ++i) {
    awaitRping(*second);
    ASSERT_TRUE(second->write("RPING"));
    // The worker reads the echo before the test moves time past its deadline.
    waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_reserved", Eq(2 + i));
  }
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*first));
  EXPECT_THAT(first->data(), testing::Not(HasSubstr("RPING")));
  EXPECT_EQ(1, acceptorCounter("onboarded"));
  first->close();
  second->close();
}

// A request reaches the node over its onboarded tunnel, with no parked tunnel and no fallback
// connect, so the pool's connection spoke HTTP/2 on the tunnel right after the echo.
TEST_P(ReverseTunnelOnboardingIntegrationTest, RequestUsesTheTunnelOnboardedWithNoPriorRequest) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeOnboarding();
  auto peer = openTunnel();
  awaitRping(*peer);
  ASSERT_TRUE(peer->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  timeSystem().advanceTimeWait(std::chrono::milliseconds(4500));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peer));

  auto client = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(client->write("GET /data HTTP/1.1\r\nHost: backend\r\nx-tunnel-id: node-1\r\n\r\n"));
  std::optional<uint32_t> stream;
  Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
  while (!stream.has_value() && bound.withinBound()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    while (peer->data().size() >= Http2Frame::HeaderSize) {
      Http2Frame frame;
      frame.setHeader(absl::string_view(peer->data()).substr(0, Http2Frame::HeaderSize));
      const size_t frame_size = Http2Frame::HeaderSize + frame.payloadSize();
      if (peer->data().size() < frame_size) {
        break;
      }
      peer->clearData(frame_size);
      if (frame.type() == Http2Frame::Type::Headers) {
        stream = frame.streamId();
        break;
      }
    }
  }
  ASSERT_TRUE(stream.has_value());
  ASSERT_TRUE(
      peer->write(absl::StrCat(std::string(Http2Frame::makeHeadersFrameWithStatus(
                                   "200", *stream, Http2Frame::HeadersFlags::EndHeaders)),
                               std::string(Http2Frame::makeDataFrame(
                                   *stream, "onboarded", Http2Frame::DataFlags::EndStream)))));
  ASSERT_TRUE(client->waitForTcpResponse(HasSubstr("onboarded")));
  EXPECT_EQ(1,
            test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_total")->value());
  EXPECT_EQ(0, acceptorCounter("fallback_no_reverse_socket"));
  client->close();
  peer->close();
}

// The cluster's HTTP/2 keepalive closes an onboarded tunnel whose path went silent, and a close
// within the failure window counts as a failed onboarding.
TEST_P(ReverseTunnelOnboardingIntegrationTest, KeepaliveClosesASilentOnboardedPath) {
  initializeOnboarding();
  auto peer = openTunnel();
  awaitRping(*peer);
  ASSERT_TRUE(peer->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));

  // The initiator never speaks HTTP/2, as one that does not serve it. The pool's first PING
  // goes out 4 s after onboarding and its 12 s timeout closes the tunnel.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(4500));
  using Http2Frame = Http::Http2::Http2Frame;
  ASSERT_TRUE(peer->waitForTcpResponse(testing::StartsWith(Http2Frame::Preamble)));
  peer->clearData(sizeof(Http2Frame::Preamble) - 1);
  std::optional<Http2Frame::Type> frame;
  do {
    frame = readFrameType(*peer);
  } while (frame.has_value() && *frame != Http2Frame::Type::Ping);
  ASSERT_EQ(frame, Http2Frame::Type::Ping);
  timeSystem().advanceTimeWait(std::chrono::seconds(12));
  peer->waitForDisconnect();
  waitForCounterInPlace("cluster.reverse_connection_cluster.http2.keepalive_timeout", Eq(1));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_failed", Eq(1));

  // The node's redial backs off, so it stays parked with RPING.
  auto redial = openTunnel();
  awaitRping(*redial);
  ASSERT_TRUE(redial->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_refused", Eq(1));
  EXPECT_EQ(1, acceptorCounter("onboarded"));
  awaitRping(*redial);
  redial->close();
}

// Turning the runtime flag off stops new onboarding at once and on again resumes it.
TEST_P(ReverseTunnelOnboardingIntegrationTest, RuntimeFlagTurnsOnboardingOff) {
  initializeOnboarding({.enabled_runtime_key = "reverse_tunnel.onboarding_enabled"});
  setRuntime("reverse_tunnel.onboarding_enabled", "false");
  auto peer = openTunnel();
  awaitRping(*peer);
  ASSERT_TRUE(peer->write("RPING"));
  // The worker read the answered echo while the flag was off.
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_disabled", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarded"));
  awaitRping(*peer);

  setRuntime("reverse_tunnel.onboarding_enabled", "true");
  ASSERT_TRUE(peer->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  timeSystem().advanceTimeWait(std::chrono::milliseconds(4500));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peer));
  peer->close();
}

// An initiator that serves HTTP/2 and then hangs is closed by the cluster's keepalive.
TEST_P(ReverseTunnelOnboardingIntegrationTest, KeepaliveClosesAHungInitiator) {
  initializeOnboarding();
  auto peer = openTunnel();
  awaitRping(*peer);
  ASSERT_TRUE(peer->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  timeSystem().advanceTimeWait(std::chrono::milliseconds(4500));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*peer));
  // The responder acks the initiator's settings, so it read them before time moves on.
  using Http2Frame = Http::Http2::Http2Frame;
  bool settings_acked = false;
  while (!settings_acked) {
    ASSERT_TRUE(peer->waitForData(Http2Frame::HeaderSize));
    Http2Frame frame;
    frame.setHeader(peer->data());
    const size_t frame_size = Http2Frame::HeaderSize + frame.payloadSize();
    ASSERT_TRUE(peer->waitForData(frame_size));
    // The flags are the frame header's fifth byte.
    settings_acked = frame.type() == Http2Frame::Type::Settings &&
                     (frame.data()[4] & static_cast<uint8_t>(Http2Frame::SettingsFlags::Ack)) != 0;
    peer->clearData(frame_size);
  }
  // The initiator answers no PING from here on.
  timeSystem().advanceTimeWait(std::chrono::seconds(13));
  peer->waitForDisconnect();
  waitForCounterInPlace("cluster.reverse_connection_cluster.http2.keepalive_timeout", Eq(1));
}

// Returns the listener with its reverse tunnel filter's typed config changed by update.
envoy::config::listener::v3::Listener updatedTunnelListener(
    const envoy::config::listener::v3::Listener& listener,
    const std::function<
        void(envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel&)>& update) {
  envoy::config::listener::v3::Listener updated = listener;
  auto* filter = updated.mutable_filter_chains(0)->mutable_filters(1);
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel config;
  EXPECT_TRUE(filter->typed_config().UnpackTo(&config));
  update(config);
  EXPECT_TRUE(filter->mutable_typed_config()->PackFrom(config));
  return updated;
}

// An in-place update that changes the onboarding filter's config stops the old config's parked
// tunnels at the new config's first tunnel, with no wait on the 600 s drain.
TEST_P(ReverseTunnelOnboardingIntegrationTest, InPlaceValidationChangeStopsParkedTunnels) {
  drain_time_ = std::chrono::seconds(600);
  initializeOnboarding();
  auto old_tunnel = openTunnel();

  const auto original = config_helper_.bootstrap().static_resources().listeners(0);
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([original](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    *bootstrap.mutable_static_resources()->mutable_listeners(0) = updatedTunnelListener(
        original,
        [](envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& config) {
          config.mutable_validation()->set_emit_dynamic_metadata(true);
        });
  });
  updated_config.setLds("1");
  waitForCounterInPlace("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForWorkerThreads();

  auto new_tunnel = openTunnel();
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_superseded", Eq(1));
  awaitRping(*old_tunnel);
  ASSERT_TRUE(old_tunnel->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_stale", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarded"));
  old_tunnel->close();
  new_tunnel->close();
}

// An in-place update that changes only a sibling filter chain keeps the onboarding chain, whose
// tunnels keep onboarding.
TEST_P(ReverseTunnelOnboardingIntegrationTest, InPlaceSiblingChangeKeepsTheOnboardingChain) {
  initializeOnboarding({.sibling_chain = true});
  auto before = openTunnel();
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_filter_chains(1)
        ->mutable_filter_chain_match()
        ->mutable_destination_port()
        ->set_value(2);
  });
  updated_config.setLds("1");
  waitForCounterInPlace("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForWorkerThreads();

  auto after = openTunnel();
  awaitRping(*after);
  ASSERT_TRUE(after->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarding_superseded"));
  EXPECT_EQ(0, acceptorCounter("onboarding_stale"));
  before->close();
  after->close();
}

// Two filter chains of one listener cannot onboard into one cluster.
TEST_P(ReverseTunnelOnboardingIntegrationTest, TwoChainsOfOneListenerOnOneClusterFailToLoad) {
  EXPECT_DEATH(initializeOnboarding({.second_chain_same_cluster = true}),
               "a second filter chain of this listener onboards into cluster");
}

// An in-place update that adds a second chain onboarding into the same cluster loads, since the
// kept chain is not rebuilt with it, and the two behave as two listeners do: the kept chain keeps
// onboarding until the newer chain accepts a tunnel.
TEST_P(ReverseTunnelOnboardingIntegrationTest, InPlaceAddOfASecondChainOnTheClusterLoads) {
  initializeOnboarding();
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    auto chain = listener->filter_chains(0);
    chain.mutable_filter_chain_match()->mutable_destination_port()->set_value(1);
    listener->add_filter_chains()->Swap(&chain);
  });
  updated_config.setLds("1");
  waitForCounterInPlace("listener_manager.listener_in_place_updated", Eq(1));
  test_server_->waitForWorkerThreads();

  auto tunnel = openTunnel();
  awaitRping(*tunnel);
  ASSERT_TRUE(tunnel->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarding_superseded"));
  tunnel->close();
}

// With two listeners onboarding into one cluster, the newer one onboards once it has accepted a
// tunnel, whichever accepts first, and the older one's tunnels count as stale and stay on RPING.
TEST_P(ReverseTunnelOnboardingIntegrationTest, OfTwoListenersTheNewerOnboards) {
  initializeOnboarding({.second_listener = true});
  auto second = openTunnelOn(lookupPort("second_tunnel_listener"));
  // The older listener's tunnel, accepted later, changes nothing.
  auto first = openTunnelOn(lookupPort("listener_0"));

  timeSystem().advanceTimeWait(std::chrono::milliseconds(1200));
  ASSERT_TRUE(first->waitForTcpResponse(HasSubstr("RPING")));
  first->clearData();
  ASSERT_TRUE(second->waitForTcpResponse(HasSubstr("RPING")));
  second->clearData();
  ASSERT_TRUE(first->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_stale", Eq(1));
  ASSERT_TRUE(second->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  EXPECT_EQ(0, acceptorCounter("onboarding_superseded"));
  first->close();
  second->close();
}

// A listener moved to a new port in one LDS push, which removes the old listener and adds the
// new one, loads and takes over onboarding at its first tunnel while the old one drains.
TEST_P(ReverseTunnelOnboardingIntegrationTest, ListenerMovedToANewPortTakesOver) {
  drain_time_ = std::chrono::seconds(600);
  initializeOnboarding();
  auto old_tunnel = openTunnel();
  ConfigHelper updated_config(GetParam(), config_helper_.bootstrap());
  updated_config.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto moved = bootstrap.static_resources().listeners(0);
    moved.set_name("moved_listener");
    moved.set_stat_prefix("moved_listener");
    bootstrap.mutable_static_resources()->mutable_listeners()->DeleteSubrange(0, 1);
    bootstrap.mutable_static_resources()->add_listeners()->Swap(&moved);
  });
  updated_config.setLds("1");
  waitForCounterInPlace("listener_manager.listener_removed", Eq(1));
  test_server_->waitForWorkerThreads();
  uint32_t port = 0;
  Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
  while ((port = listenerPort("moved_listener")) == 0) {
    ASSERT_TRUE(bound.withinBound());
    absl::SleepFor(absl::Milliseconds(5));
  }

  auto new_tunnel = openTunnelOn(port);
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_superseded", Eq(1));
  timeSystem().advanceTimeWait(std::chrono::milliseconds(1200));
  ASSERT_TRUE(old_tunnel->waitForTcpResponse(HasSubstr("RPING")));
  old_tunnel->clearData();
  ASSERT_TRUE(new_tunnel->waitForTcpResponse(HasSubstr("RPING")));
  new_tunnel->clearData();
  ASSERT_TRUE(old_tunnel->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarding_stale", Eq(1));
  ASSERT_TRUE(new_tunnel->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));
  old_tunnel->close();
  new_tunnel->close();
}

// An update that unsets onboarding stops the old tunnels only when the old filter config is
// destroyed at the end of its drain, while the runtime flag stops onboarding at once.
TEST_P(ReverseTunnelOnboardingIntegrationTest, UnsetOnboardingStopsAtTheEndOfTheDrain) {
  const auto update = [](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    *listener = updatedTunnelListener(
        *listener,
        [](envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel& config) {
          config.clear_onboarding();
        });
    // A change outside the filter chains takes the full listener update path.
    listener->mutable_per_connection_buffer_limit_bytes()->set_value(32768);
  };
  verifyOnboardingStopsAtDrainEnd(update, "listener_manager.listener_modified");
}

// A removed listener's parked tunnels keep onboarding until its filter config is destroyed at
// the end of its drain.
TEST_P(ReverseTunnelOnboardingIntegrationTest, RemovedListenerStopsOnboardingWithItsConfig) {
  verifyOnboardingStopsAtDrainEnd(
      [](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        bootstrap.mutable_static_resources()->mutable_listeners()->DeleteSubrange(0, 1);
      },
      "listener_manager.listener_removed");
}

// Under tenant isolation two tenants' tunnels of one node id key two hosts, so a request of
// tenant B never rides tenant A's onboarded connection.
TEST_P(ReverseTunnelOnboardingIntegrationTest, TenantsOfOneNodeIdKeepTheirOwnPools) {
  using Http2Frame = Http::Http2::Http2Frame;
  initializeOnboarding({.node_id_format = "", .tenant_isolation = true});
  auto tunnel_a = openTenantTunnel("tenant-a");
  auto tunnel_b = openTenantTunnel("tenant-b");

  // Only tenant A's tunnel answers its RPING, so only it onboards.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(1200));
  ASSERT_TRUE(tunnel_a->waitForTcpResponse(HasSubstr("RPING")));
  tunnel_a->clearData();
  ASSERT_TRUE(tunnel_b->waitForTcpResponse(HasSubstr("RPING")));
  tunnel_b->clearData();
  ASSERT_TRUE(tunnel_a->write("RPING"));
  waitForCounterInPlace("reverse_tunnel_acceptor.onboarded", Eq(1));

  // Tenant B's request for the same node id takes tenant B's parked tunnel through a pool of its
  // own.
  auto client_b = makeTcpConnection(lookupPort("connect_listener"));
  ASSERT_TRUE(client_b->write("GET /data HTTP/1.1\r\nHost: backend\r\nx-tunnel-id: "
                              "node-1\r\nx-tenant-id: tenant-b\r\n\r\n"));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*tunnel_b));
  const auto stream_b = waitForHeaders(*tunnel_b);
  ASSERT_TRUE(stream_b.has_value());
  ASSERT_TRUE(
      tunnel_b->write(absl::StrCat(std::string(Http2Frame::makeHeadersFrameWithStatus(
                                       "200", *stream_b, Http2Frame::HeadersFlags::EndHeaders)),
                                   std::string(Http2Frame::makeDataFrame(
                                       *stream_b, "tenant-b", Http2Frame::DataFlags::EndStream)))));
  ASSERT_TRUE(client_b->waitForTcpResponse(HasSubstr("tenant-b")));
  client_b->close();
  EXPECT_EQ(2,
            test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_total")->value());

  // Tenant A's onboarded connection sends its first frames at its first keepalive and carried
  // no request of tenant B.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(4500));
  ASSERT_NO_FATAL_FAILURE(acceptHttp2Session(*tunnel_a));
  EXPECT_FALSE(waitForHeadersWithin(*tunnel_a, std::chrono::milliseconds(100)));

  // Tenant A's request rides its onboarded connection, with no new connection.
  ASSERT_NO_FATAL_FAILURE(requestThrough(*tunnel_a, "tenant-a"));
  EXPECT_EQ(2,
            test_server_->counter("cluster.reverse_connection_cluster.upstream_cx_total")->value());
  EXPECT_EQ(0, acceptorCounter("fallback_no_reverse_socket"));
  tunnel_a->close();
  tunnel_b->close();
}

// The identity binding is an allowlist, so a length suffix, an operator that reads the
// certificate issuer and one that reads the handshake's own headers fail to load.
TEST_P(ReverseTunnelOnboardingIntegrationTest, IdentityBindingOutsideTheAllowlistFailsToLoad) {
  for (const std::string format :
       {"%FILTER_STATE(expected_node_id:PLAIN):10%", "%DOWNSTREAM_PEER_ISSUER%",
        "%REQ(x-envoy-reverse-tunnel-node-id)%"}) {
    EXPECT_DEATH(initializeOnboarding({.node_id_format = format}),
                 "needs validation.node_id_format")
        << format;
  }
}

} // namespace
} // namespace ReverseTunnel
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
