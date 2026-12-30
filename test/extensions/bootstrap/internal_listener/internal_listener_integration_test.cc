#include "envoy/common/platform.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/bootstrap/internal_listener/v3/internal_listener.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/network/connection.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stream_info/stream_info.h"

#include "source/common/config/api_version.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/integration/base_integration_test.h"
#include "test/integration/http_integration.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/resources.h"
#include "test/test_common/simulated_time_system.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Eq;
namespace Envoy {
namespace {

class InternalListenerIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                        public BaseIntegrationTest {
public:
  InternalListenerIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::tcpProxyConfig()) {}

  void initialize() override {
    config_helper_.renameListener("tcp");
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto& listener = *bootstrap.mutable_static_resources()->mutable_listeners(0);
      listener.mutable_internal_listener();
      listener.clear_address();
    });
    config_helper_.addBootstrapExtension(R"EOF(
name: envoy.bootstrap.internal_listener
typed_config:
  "@type": "type.googleapis.com/envoy.extensions.bootstrap.internal_listener.v3.InternalListener"
)EOF");
    BaseIntegrationTest::initialize();
  }
};

TEST_P(InternalListenerIntegrationTest, BasicConfigUpdate) {
  initialize();
  EXPECT_EQ(1, test_server_->counter("listener_manager.lds.update_success")->value());

  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        (*(*listener->mutable_metadata()->mutable_filter_metadata())["random_filter_name"]
              .mutable_fields())["random_key"]
            .set_number_value(1);
        listener->clear_address();
      });

  new_config_helper.setLds("1");

  test_server_->waitForCounter("listener_manager.listener_modified", Eq(1));
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(0));
}

TEST_P(InternalListenerIntegrationTest, InplaceUpdate) {
  initialize();
  EXPECT_EQ(1, test_server_->counter("listener_manager.lds.update_success")->value());

  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        auto new_filter_chain = *listener->mutable_filter_chains(0);
        listener->mutable_filter_chains()->Add()->MergeFrom(new_filter_chain);
        *(listener->mutable_filter_chains(1)
              ->mutable_filter_chain_match()
              ->mutable_application_protocols()
              ->Add()) = "alpn";
        listener->clear_address();
      });

  new_config_helper.setLds("1");

  test_server_->waitForCounter("listener_manager.listener_modified", Eq(1));
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(0));
}

TEST_P(InternalListenerIntegrationTest, DeleteListener) {
  initialize();
  EXPECT_EQ(1, test_server_->counter("listener_manager.lds.update_success")->value());

  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        bootstrap.mutable_static_resources()->mutable_listeners()->RemoveLast();
      });

  new_config_helper.setLds("1");

  test_server_->waitForCounter("listener_manager.listener_removed", Eq(1));
  test_server_->waitForGauge("listener_manager.total_listeners_draining", Eq(0));
}

INSTANTIATE_TEST_SUITE_P(IpVersions, InternalListenerIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

#if ENVOY_PLATFORM_ENABLE_SEND_RST
class InternalListenerResetIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public BaseIntegrationTest {
public:
  InternalListenerResetIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::tcpProxyConfig()) {
    enableHalfClose(false);
  }

  void setupAccessLog() {
    real_access_log_path_ = TestEnvironment::temporaryPath(fmt::format(
        "real_access_log{}{}.txt", version_ == Network::Address::IpVersion::v4 ? "v4" : "v6",
        TestUtility::uniqueFilename()));
    internal_access_log_path_ = TestEnvironment::temporaryPath(fmt::format(
        "internal_access_log{}{}.txt", version_ == Network::Address::IpVersion::v4 ? "v4" : "v6",
        TestUtility::uniqueFilename()));
  }

  void initialize() override {
    config_helper_.renameListener("real_listener");
    config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Add internal listener bootstrap extension.
      auto* bootstrap_extension = bootstrap.add_bootstrap_extensions();
      bootstrap_extension->set_name("envoy.bootstrap.internal_listener");
      envoy::extensions::bootstrap::internal_listener::v3::InternalListener
          internal_listener_config;
      std::ignore = bootstrap_extension->mutable_typed_config()->PackFrom(internal_listener_config);

      // Add internal cluster pointing to the internal listener.
      auto* internal_cluster = bootstrap.mutable_static_resources()->add_clusters();
      internal_cluster->set_name("cluster_internal");
      auto* load_assignment = internal_cluster->mutable_load_assignment();
      load_assignment->set_cluster_name("cluster_internal");
      load_assignment->add_endpoints()
          ->add_lb_endpoints()
          ->mutable_endpoint()
          ->mutable_address()
          ->mutable_envoy_internal_address()
          ->set_server_listener_name("internal_listener");

      // Configure real listener (listener 0) to route to "cluster_internal".
      auto* config_blob = bootstrap.mutable_static_resources()
                              ->mutable_listeners(0)
                              ->mutable_filter_chains(0)
                              ->mutable_filters(0)
                              ->mutable_typed_config();
      auto tcp_proxy_config =
          MessageUtil::anyConvert<envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy>(
              *config_blob);
      tcp_proxy_config.set_cluster("cluster_internal");
      tcp_proxy_config.set_stat_prefix("tcp_proxy_real");
      if (!real_access_log_path_.empty()) {
        auto* access_log = tcp_proxy_config.add_access_log();
        access_log->set_name("accesslog_real");
        envoy::extensions::access_loggers::file::v3::FileAccessLog access_log_config;
        access_log_config.set_path(real_access_log_path_);
        access_log_config.mutable_log_format()->mutable_text_format_source()->set_inline_string(
            "%UPSTREAM_DETECTED_CLOSE_TYPE%");
        std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
      }
      std::ignore = config_blob->PackFrom(tcp_proxy_config);

      // Add the internal listener that routes to "cluster_0" (fake upstream).
      auto* internal_listener = bootstrap.mutable_static_resources()->add_listeners();
      internal_listener->set_name("internal_listener");
      internal_listener->mutable_internal_listener();
      auto* internal_filter = internal_listener->add_filter_chains()->add_filters();
      internal_filter->set_name("tcp_proxy");
      envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy internal_tcp_proxy;
      internal_tcp_proxy.set_cluster("cluster_0");
      internal_tcp_proxy.set_stat_prefix("tcp_proxy_internal");
      if (!internal_access_log_path_.empty()) {
        auto* access_log = internal_tcp_proxy.add_access_log();
        access_log->set_name("accesslog_internal");
        envoy::extensions::access_loggers::file::v3::FileAccessLog access_log_config;
        access_log_config.set_path(internal_access_log_path_);
        access_log_config.mutable_log_format()->mutable_text_format_source()->set_inline_string(
            "%DOWNSTREAM_DETECTED_CLOSE_TYPE%");
        std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
      }
      std::ignore = internal_filter->mutable_typed_config()->PackFrom(internal_tcp_proxy);
    });

    BaseIntegrationTest::initialize();
  }

  std::string real_access_log_path_;
  std::string internal_access_log_path_;
};

// Verifies that downstream RST sent to the real listener propagates across the internal listener
// to the upstream connection as an RST.
TEST_P(InternalListenerResetIntegrationTest, DownstreamRstPropagation) {
  setupAccessLog();
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("real_listener"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Downstream sends RST.
  tcp_client->close(Network::ConnectionCloseType::AbortReset);

  // Upstream should receive RST through the internal listener.
  ASSERT_TRUE(fake_upstream_connection->waitForRstDisconnect());

  // Internal listener should detect the downstream reset from the user-space socket.
  auto log_result = waitForAccessLog(internal_access_log_path_);
  EXPECT_THAT(log_result, testing::Eq("RemoteReset"));
}

// Verifies that when the runtime feature is disabled, downstream RST is NOT propagated as RST
// (it closes gracefully with a FIN instead).
TEST_P(InternalListenerResetIntegrationTest, DownstreamRstPropagationDisabled) {
  setupAccessLog();
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false");
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("real_listener"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Downstream sends RST.
  tcp_client->close(Network::ConnectionCloseType::AbortReset);

  // Upstream should disconnect normally (FIN), NOT an RST disconnect.
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());

  // Internal listener should detect a normal downstream close (not RemoteReset).
  auto log_result = waitForAccessLog(internal_access_log_path_);
  EXPECT_THAT(log_result, testing::Eq("Normal"));
}

// Verifies that upstream RST propagates back across the internal listener to the real listener
// downstream client.
TEST_P(InternalListenerResetIntegrationTest, UpstreamRstPropagation) {
  setupAccessLog();
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("real_listener"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Upstream sends RST.
  ASSERT_TRUE(fake_upstream_connection->close(Network::ConnectionCloseType::AbortReset));
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());

  // Downstream should receive disconnect.
  tcp_client->waitForDisconnect();

  // Real listener should detect the upstream reset propagated across the internal listener.
  auto log_result = waitForAccessLog(real_access_log_path_);
  EXPECT_THAT(log_result, testing::Eq("RemoteReset"));
}

// Verifies that when downstream sends half-close (FIN) across the internal listener, followed by
// a full close from the upstream, both listeners detect a Normal close rather than RemoteReset.
TEST_P(InternalListenerResetIntegrationTest, DownstreamHalfClosePreservesNormalClose) {
  setupAccessLog();
  enableHalfClose(true);
  initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("real_listener"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Downstream sends data with end_stream=true (half-close).
  ASSERT_TRUE(tcp_client->write("hello", /*end_stream=*/true));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());

  // Upstream sends response data and closes gracefully.
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  ASSERT_TRUE(fake_upstream_connection->close(Network::ConnectionCloseType::FlushWrite));
  ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());

  // Downstream should receive response data and disconnect.
  tcp_client->waitForData("world");
  tcp_client->waitForDisconnect();

  // Internal listener should detect a normal downstream close, NOT RemoteReset.
  auto internal_log = waitForAccessLog(internal_access_log_path_);
  EXPECT_THAT(internal_log, testing::Eq("Normal"));
  // Real listener should detect a normal upstream close, NOT RemoteReset.
  auto real_log = waitForAccessLog(real_access_log_path_);
  EXPECT_THAT(real_log, testing::Eq("Normal"));
}

INSTANTIATE_TEST_SUITE_P(IpVersions, InternalListenerResetIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);
#endif

void configureInternalTlsPair(envoy::config::cluster::v3::Cluster& internal_cluster,
                              envoy::config::listener::v3::FilterChain& internal_chain) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext upstream_tls;
  Ssl::initializeUpstreamTlsContextConfig(Ssl::ClientSslTransportOptions(), upstream_tls,
                                          /*connect_to_upstream=*/true);
  internal_cluster.mutable_transport_socket()->set_name("envoy.transport_sockets.tls");
  std::ignore =
      internal_cluster.mutable_transport_socket()->mutable_typed_config()->PackFrom(upstream_tls);

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext downstream_tls;
  auto* tls_cert = downstream_tls.mutable_common_tls_context()->add_tls_certificates();
  tls_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcert.pem"));
  tls_cert->mutable_private_key()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/upstreamkey.pem"));
  internal_chain.mutable_transport_socket()->set_name("envoy.transport_sockets.tls");
  std::ignore =
      internal_chain.mutable_transport_socket()->mutable_typed_config()->PackFrom(downstream_tls);
}

// Real listener tcp_proxy -> internal listener tcp_proxy tunneling over HTTP/2 CONNECT.
class InternalListenerTunnelingCloseIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  InternalListenerTunnelingCloseIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam(), ConfigHelper::tcpProxyConfig()) {
    enableHalfClose(true);
    setUpstreamProtocol(Http::CodecType::HTTP2);
  }

  void initialize() override {
    real_access_log_path_ = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
    config_helper_.renameListener("real_listener");
    config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* bootstrap_extension = bootstrap.add_bootstrap_extensions();
      bootstrap_extension->set_name("envoy.bootstrap.internal_listener");
      envoy::extensions::bootstrap::internal_listener::v3::InternalListener
          internal_listener_config;
      std::ignore = bootstrap_extension->mutable_typed_config()->PackFrom(internal_listener_config);

      auto* internal_cluster = bootstrap.mutable_static_resources()->add_clusters();
      internal_cluster->set_name("cluster_internal");
      auto* load_assignment = internal_cluster->mutable_load_assignment();
      load_assignment->set_cluster_name("cluster_internal");
      load_assignment->add_endpoints()
          ->add_lb_endpoints()
          ->mutable_endpoint()
          ->mutable_address()
          ->mutable_envoy_internal_address()
          ->set_server_listener_name("internal_listener");

      auto* config_blob = bootstrap.mutable_static_resources()
                              ->mutable_listeners(0)
                              ->mutable_filter_chains(0)
                              ->mutable_filters(0)
                              ->mutable_typed_config();
      auto tcp_proxy_config =
          MessageUtil::anyConvert<envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy>(
              *config_blob);
      tcp_proxy_config.set_cluster("cluster_internal");
      tcp_proxy_config.set_stat_prefix("tcp_proxy_real");
      auto* access_log = tcp_proxy_config.add_access_log();
      access_log->set_name("accesslog_real");
      envoy::extensions::access_loggers::file::v3::FileAccessLog access_log_config;
      access_log_config.set_path(real_access_log_path_);
      access_log_config.mutable_log_format()->mutable_text_format_source()->set_inline_string(
          "%UPSTREAM_DETECTED_CLOSE_TYPE% %RESPONSE_FLAGS%");
      std::ignore = access_log->mutable_typed_config()->PackFrom(access_log_config);
      std::ignore = config_blob->PackFrom(tcp_proxy_config);

      auto* internal_listener = bootstrap.mutable_static_resources()->add_listeners();
      internal_listener->set_name("internal_listener");
      internal_listener->mutable_internal_listener();
      auto* internal_chain = internal_listener->add_filter_chains();
      auto* internal_filter = internal_chain->add_filters();
      internal_filter->set_name("tcp_proxy");
      envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy internal_tcp_proxy;
      internal_tcp_proxy.set_cluster("cluster_0");
      internal_tcp_proxy.set_stat_prefix("tcp_proxy_internal");
      internal_tcp_proxy.mutable_tunneling_config()->set_hostname("foo.lyft.com:80");
      std::ignore = internal_filter->mutable_typed_config()->PackFrom(internal_tcp_proxy);

      if (enable_internal_tls_) {
        configureInternalTlsPair(*internal_cluster, *internal_chain);
      }
    });
    HttpIntegrationTest::initialize();
  }

  void expectNoInternalTlsErrors() {
    EXPECT_EQ(0, test_server_->counter("cluster.cluster_internal.ssl.connection_error")->value());
    EXPECT_EQ(
        0, test_server_->counter("listener.envoy_internal_internal_listener.ssl.connection_error")
               ->value());
  }

  void setUpTunnel() {
    tcp_client_ = makeTcpConnection(lookupPort("real_listener"));
    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
    upstream_request_->encodeHeaders(default_response_headers_, false);

    ASSERT_TRUE(tcp_client_->write("hello"));
    ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 5));
  }

  std::string real_access_log_path_;
  IntegrationTcpClientPtr tcp_client_;
  bool enable_internal_tls_{false};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, InternalListenerTunnelingCloseIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Upstream half-closes (shutdown(WR) only) while client stays open: internal connection stays open
// for client->upstream data until the client closes, then closes as Normal.
TEST_P(InternalListenerTunnelingCloseIntegrationTest, UpstreamEndStreamPreservesHalfClose) {
  initialize();
  setUpTunnel();
  upstream_request_->encodeData("world", true);
  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();

  ASSERT_TRUE(tcp_client_->write("tail", /*end_stream=*/true));
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 9));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  tcp_client_->close();
}

// Deterministic 1-turn schedule: upstream sends end_stream + reset in a single dispatcher callback
// while client write side stays open. Both listeners must drain cleanly BEFORE
// tcp_client_->close().
TEST_P(InternalListenerTunnelingCloseIntegrationTest, UpstreamEndStreamAndResetOneTurnClientOpen) {
  initialize();
  setUpTunnel();
  upstream_request_->postToConnectionThread([this]() {
    upstream_request_->encodeData("world", true);
    upstream_request_->encodeResetStream();
  });

  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();
  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  tcp_client_->close();
}

// Deterministic 2-turn schedule: client observes EOF from turn 1 first, then upstream resets/closes
// on turn 2 while client write side is still open. Must not leak or reset.
TEST_P(InternalListenerTunnelingCloseIntegrationTest,
       UpstreamEndStreamThenLateResetTwoTurnClientOpen) {
  initialize();
  setUpTunnel();
  upstream_request_->encodeData("world", true);
  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();

  upstream_request_->encodeResetStream();
  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  tcp_client_->close();
}

TEST_P(InternalListenerTunnelingCloseIntegrationTest,
       UpstreamEndStreamAndResetUserSpaceRstDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false");
  initialize();
  setUpTunnel();
  upstream_request_->postToConnectionThread([this]() {
    upstream_request_->encodeData("world", true);
    upstream_request_->encodeResetStream();
  });

  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();
  tcp_client_->close();
  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
}

// TLS between the real listener's upstream connection and the internal listener (SslSocket on both
// ends of the user-space socket pair). SslSocket::doRead stops at close_notify
// (SSL_ERROR_ZERO_RETURN) without issuing an extra empty BIO_read on the user-space IoHandle, so
// the peer full close must be detected via IoHandle::wasPeerFullyClosed() rather than read().
TEST_P(InternalListenerTunnelingCloseIntegrationTest,
       TlsUpstreamEndStreamAndResetOneTurnClientOpen) {
  enable_internal_tls_ = true;
  initialize();
  setUpTunnel();
  upstream_request_->postToConnectionThread([this]() {
    upstream_request_->encodeData("world", true);
    upstream_request_->encodeResetStream();
  });

  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();
  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  expectNoInternalTlsErrors();
  tcp_client_->close();
}

TEST_P(InternalListenerTunnelingCloseIntegrationTest,
       TlsUpstreamEndStreamThenLateResetTwoTurnClientOpen) {
  enable_internal_tls_ = true;
  initialize();
  setUpTunnel();
  upstream_request_->encodeData("world", true);
  tcp_client_->waitForData("world");
  tcp_client_->waitForHalfClose();

  upstream_request_->encodeResetStream();
  EXPECT_THAT(waitForAccessLog(real_access_log_path_), Eq("Normal -"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  expectNoInternalTlsErrors();
  tcp_client_->close();
}

// Outer HCM terminating HTTP/2 CONNECT (Http::Tcp::TcpUpstream) -> cluster_internal ->
// internal_listener (HTTP/1.1 HCM Connection: close, or H2 tunneling tcp_proxy).
class InternalListenerConnectTerminationIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  InternalListenerConnectTerminationIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam(), ConfigHelper::httpProxyConfig()) {
    enableHalfClose(true);
  }

  void initialize() override {
    if (internal_uses_h2_tunnel_) {
      setUpstreamProtocol(Http::CodecType::HTTP2);
    }
    useAccessLog("%RESPONSE_CODE% %RESPONSE_FLAGS% %UPSTREAM_DETECTED_CLOSE_TYPE%");
    config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* bootstrap_extension = bootstrap.add_bootstrap_extensions();
      bootstrap_extension->set_name("envoy.bootstrap.internal_listener");
      envoy::extensions::bootstrap::internal_listener::v3::InternalListener
          internal_listener_config;
      std::ignore = bootstrap_extension->mutable_typed_config()->PackFrom(internal_listener_config);

      auto* internal_cluster = bootstrap.mutable_static_resources()->add_clusters();
      internal_cluster->set_name("cluster_internal");
      auto* load_assignment = internal_cluster->mutable_load_assignment();
      load_assignment->set_cluster_name("cluster_internal");
      load_assignment->add_endpoints()
          ->add_lb_endpoints()
          ->mutable_endpoint()
          ->mutable_address()
          ->mutable_envoy_internal_address()
          ->set_server_listener_name("internal_listener");

      // Clone listener 0's valid HCM before re-pointing listener 0 to terminate CONNECT into
      // cluster_internal.
      auto* outer_filter_blob = bootstrap.mutable_static_resources()
                                    ->mutable_listeners(0)
                                    ->mutable_filter_chains(0)
                                    ->mutable_filters(0)
                                    ->mutable_typed_config();
      auto outer_hcm = MessageUtil::anyConvert<
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager>(
          *outer_filter_blob);
      auto inner_hcm = outer_hcm;
      inner_hcm.set_stat_prefix("http_internal");
      inner_hcm.set_codec_type(envoy::extensions::filters::network::http_connection_manager::v3::
                                   HttpConnectionManager::HTTP1);
      inner_hcm.clear_access_log();

      outer_hcm.mutable_route_config()
          ->mutable_virtual_hosts(0)
          ->mutable_routes(0)
          ->mutable_route()
          ->set_cluster("cluster_internal");
      ConfigHelper::setConnectConfig(outer_hcm, /*terminate_connect=*/true, /*allow_post=*/false);
      if (bandwidth_limit_kbps_ != 0) {
        auto* bandwidth_filter = outer_hcm.add_http_filters();
        TestUtility::loadFromYaml(absl::StrCat(R"EOF(
name: envoy.filters.http.bandwidth_share
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.bandwidth_share.v3.BandwidthShare
  response_limit:
    bucket_id: connect_response
    kbps: {default_value: )EOF",
                                               bandwidth_limit_kbps_, "}"),
                                  *bandwidth_filter);
        // Encoder iteration is reversed, so put the limiter before the router.
        outer_hcm.mutable_http_filters()->SwapElements(0, outer_hcm.http_filters_size() - 1);
      }
      std::ignore = outer_filter_blob->PackFrom(outer_hcm);

      auto* internal_listener = bootstrap.mutable_static_resources()->add_listeners();
      internal_listener->set_name("internal_listener");
      internal_listener->mutable_internal_listener();
      auto* internal_chain = internal_listener->add_filter_chains();
      auto* internal_filter = internal_chain->add_filters();
      if (internal_uses_h2_tunnel_) {
        internal_filter->set_name("tcp_proxy");
        envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy internal_tcp_proxy;
        internal_tcp_proxy.set_cluster("cluster_0");
        internal_tcp_proxy.set_stat_prefix("tcp_proxy_internal");
        internal_tcp_proxy.mutable_tunneling_config()->set_hostname("foo.lyft.com:80");
        std::ignore = internal_filter->mutable_typed_config()->PackFrom(internal_tcp_proxy);
      } else {
        internal_filter->set_name("http");
        std::ignore = internal_filter->mutable_typed_config()->PackFrom(inner_hcm);
      }

      if (enable_internal_tls_) {
        configureInternalTlsPair(*internal_cluster, *internal_chain);
      }
    });
    HttpIntegrationTest::initialize();
  }

  void sendHttp1ResponseOverConnectTunnel(const std::string& payload,
                                          IntegrationStreamDecoderPtr& response) {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto encoder_decoder = codec_client_->startRequest(
        Http::TestRequestHeaderMapImpl{{":method", "CONNECT"}, {":authority", "foo.lyft.com:80"}});
    request_encoder_ = &encoder_decoder.first;
    response = std::move(encoder_decoder.second);
    response->waitForHeaders();
    EXPECT_EQ("200", response->headers().getStatusValue());

    // Send an HTTP/1.1 request with Connection: close inside the tunnel while keeping
    // the CONNECT request open (end_stream=false).
    codec_client_->sendData(*request_encoder_,
                            "GET / HTTP/1.1\r\nHost: foo.lyft.com\r\nConnection: close\r\n\r\n",
                            /*end_stream=*/false);

    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

    upstream_request_->encodeHeaders(
        Http::TestResponseHeaderMapImpl{{":status", "200"},
                                        {"content-length", std::to_string(payload.size())}},
        false);
    upstream_request_->encodeData(payload, true);
  }

  void runHttp1ConnectionCloseOverHttp2ConnectTunnel(const std::string& payload = "world") {
    IntegrationStreamDecoderPtr response;
    sendHttp1ResponseOverConnectTunnel(payload, response);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_THAT(response->body(), testing::HasSubstr(absl::StrCat("\r\n\r\n", payload)));

    // Because the client request half is still open, RFC 9113 section 8.1 closes the stream via
    // RST_STREAM(NO_ERROR) (RemoteResetNoError), not INTERNAL_ERROR (RemoteReset).
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (!response->reset() && bound.withinBound()) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    ASSERT_TRUE(response->reset());
    EXPECT_EQ(Http::StreamResetReason::RemoteResetNoError, response->resetReason());
    expectTunnelConnectionsClosed();
  }

  void expectTunnelConnectionsClosed() {
    EXPECT_THAT(waitForAccessLog(access_log_name_), Eq("200 - Normal"));
    test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                               Eq(0));
    test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
    cleanupUpstreamAndDownstream();
  }

  uint64_t bandwidth_limit_kbps_{0};
  bool enable_internal_tls_{false};
  bool internal_uses_h2_tunnel_{false};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, InternalListenerConnectTerminationIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       InternalHttp1ConnectionCloseDeliversEndStreamAndNoErrorReset) {
  initialize();
  runHttp1ConnectionCloseOverHttp2ConnectTunnel();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       InternalHttp1ConnectionCloseWithBandwidthFilter) {
  bandwidth_limit_kbps_ = 1024;
  initialize();
  runHttp1ConnectionCloseOverHttp2ConnectTunnel();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       InternalHttp1ConnectionCloseWithThrottledResponse) {
  bandwidth_limit_kbps_ = 1;
  initialize();
  runHttp1ConnectionCloseOverHttp2ConnectTunnel(std::string(2048, 'a'));
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       Http1ConnectDeliversFullBufferedResponseBeforeDisconnectWithDeferralDisabled) {
  // HTTP/1 must preserve the response even without clean-reset deferral.
  config_helper_.addRuntimeOverride("envoy.reloadable_features.filter_manager_defer_no_error_reset",
                                    "false");
  setDownstreamProtocol(Http::CodecType::HTTP1);
  bandwidth_limit_kbps_ = 1024;
  initialize();

  const std::string payload = "world";
  IntegrationStreamDecoderPtr response;
  sendHttp1ResponseOverConnectTunnel(payload, response);

  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_THAT(response->body(), testing::EndsWith(absl::StrCat("\r\n\r\n", payload)));
  expectTunnelConnectionsClosed();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       Http1ConnectDeliversFullThrottledResponseBeforeDisconnectWithDeferralDisabled) {
  // HTTP/1 must preserve the response even without clean-reset deferral.
  config_helper_.addRuntimeOverride("envoy.reloadable_features.filter_manager_defer_no_error_reset",
                                    "false");
  setDownstreamProtocol(Http::CodecType::HTTP1);
  bandwidth_limit_kbps_ = 1;
  initialize();

  const std::string payload = std::string(2048, 'a');
  IntegrationStreamDecoderPtr response;
  sendHttp1ResponseOverConnectTunnel(payload, response);

  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_THAT(response->body(), testing::EndsWith(absl::StrCat("\r\n\r\n", payload)));
  expectTunnelConnectionsClosed();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       Http1ConnectDeliversFullBufferedResponseBeforeDisconnectWithDeferralEnabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.filter_manager_defer_no_error_reset",
                                    "true");
  setDownstreamProtocol(Http::CodecType::HTTP1);
  bandwidth_limit_kbps_ = 1024;
  initialize();

  const std::string payload = "world";
  IntegrationStreamDecoderPtr response;
  sendHttp1ResponseOverConnectTunnel(payload, response);

  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_THAT(response->body(), testing::EndsWith(absl::StrCat("\r\n\r\n", payload)));
  expectTunnelConnectionsClosed();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       Http1ConnectDeliversFullThrottledResponseBeforeDisconnectWithDeferralEnabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.filter_manager_defer_no_error_reset",
                                    "true");
  setDownstreamProtocol(Http::CodecType::HTTP1);
  bandwidth_limit_kbps_ = 1;
  initialize();

  const std::string payload = std::string(2048, 'a');
  IntegrationStreamDecoderPtr response;
  sendHttp1ResponseOverConnectTunnel(payload, response);

  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_THAT(response->body(), testing::EndsWith(absl::StrCat("\r\n\r\n", payload)));
  expectTunnelConnectionsClosed();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       InternalHttp1ConnectionCloseOverTlsDeliversEndStreamAndNoErrorReset) {
  enable_internal_tls_ = true;
  initialize();
  runHttp1ConnectionCloseOverHttp2ConnectTunnel();
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_internal.ssl.connection_error")->value());
  EXPECT_EQ(0,
            test_server_->counter("listener.envoy_internal_internal_listener.ssl.connection_error")
                ->value());
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       InternalHttp1ConnectionCloseWithUpstreamHalfCloseDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.tcp_tunnel_allow_upstream_half_close", "false");
  initialize();
  runHttp1ConnectionCloseOverHttp2ConnectTunnel();
}

TEST_P(InternalListenerConnectTerminationIntegrationTest,
       TwoTurnUpstreamHalfCloseThenCloseThroughConnectTermination) {
  internal_uses_h2_tunnel_ = true;
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(
      Http::TestRequestHeaderMapImpl{{":method", "CONNECT"}, {":authority", "foo.lyft.com:80"}});
  request_encoder_ = &encoder_decoder.first;
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  upstream_request_->encodeHeaders(default_response_headers_, false);
  response->waitForHeaders();

  codec_client_->sendData(*request_encoder_, "hello", false);
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 5));

  // Turn 1: upstream half-closes. Client sees data + end_stream while tunnel stays half-open.
  upstream_request_->encodeData("world", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("world", response->body());
  EXPECT_FALSE(response->reset());

  // Turn 2: upstream closes the tunneled stream. Internal listener closes user-space socket B;
  // outer 'HCM' closes the downstream H2 stream with 'NO_ERROR' and zero 'UC' flags.
  upstream_request_->encodeResetStream();
  Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
  while (!response->reset() && bound.withinBound()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  ASSERT_TRUE(response->reset());
  EXPECT_EQ(Http::StreamResetReason::RemoteResetNoError, response->resetReason());

  EXPECT_THAT(waitForAccessLog(access_log_name_), Eq("200 - Normal"));
  test_server_->waitForGauge("listener.envoy_internal_internal_listener.downstream_cx_active",
                             Eq(0));
  test_server_->waitForGauge("cluster.cluster_internal.upstream_cx_active", Eq(0));
  cleanupUpstreamAndDownstream();
}

// End-to-end topology: outer HTTP router -> internal TCP proxy -> CONNECT -> HTTP application.
class InternalTunnelResponseStateIntegrationTest : public Event::TestUsingSimulatedTime,
                                                   public testing::Test,
                                                   public HttpIntegrationTest {
public:
  InternalTunnelResponseStateIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, TestEnvironment::getIpVersionsForTest().front(),
                            ConfigHelper::httpProxyConfig()) {}

  void initializeTunnel(bool publish = true) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
    config_helper_.addConfigModifier([publish](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* extension = bootstrap.add_bootstrap_extensions();
      extension->set_name("envoy.bootstrap.internal_listener");
      envoy::extensions::bootstrap::internal_listener::v3::InternalListener config;
      ASSERT_TRUE(extension->mutable_typed_config()->PackFrom(config));
      auto* resources = bootstrap.mutable_static_resources();
      auto* cluster = resources->add_clusters();
      cluster->set_name("tunnel_loopback");
      cluster->mutable_connect_timeout()->set_seconds(5);
      cluster->mutable_load_assignment()->set_cluster_name("tunnel_loopback");
      cluster->mutable_load_assignment()
          ->add_endpoints()
          ->add_lb_endpoints()
          ->mutable_endpoint()
          ->mutable_address()
          ->mutable_envoy_internal_address()
          ->set_server_listener_name("tunnel");
      auto* listener = resources->add_listeners();
      listener->set_name("tunnel");
      listener->mutable_internal_listener();
      auto* filter = listener->add_filter_chains()->add_filters();
      filter->set_name("envoy.filters.network.tcp_proxy");
      envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy proxy;
      proxy.set_stat_prefix("tunnel");
      proxy.set_cluster("cluster_0");
      proxy.mutable_tunneling_config()->set_hostname("customer.example:80");
      proxy.mutable_tunneling_config()->set_propagate_response_headers(publish);
      ASSERT_TRUE(filter->mutable_typed_config()->PackFrom(proxy));
    });
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          hcm.mutable_route_config()
              ->mutable_virtual_hosts(0)
              ->mutable_routes(0)
              ->mutable_route()
              ->set_cluster("tunnel_loopback");
        });
    log_path_ = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
    ASSERT_TRUE(config_helper_.setAccessLog(
        log_path_, "%UPSTREAM_FILTER_STATE(envoy.internal_listener.tunnel_state:FIELD:"
                   "x-destination-ip)%|%RESP(x-destination-ip)%"));
    HttpIntegrationTest::initialize();
    codec_client_ = makeHttpConnection(lookupPort("http"));
  }

  void acceptTunnel(const Http::TestResponseHeaderMapImpl& headers) {
    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
    EXPECT_EQ("CONNECT", upstream_request_->headers().getMethodValue());
    upstream_request_->encodeHeaders(headers, false);
  }

  void respondToRequest(const std::string& path, IntegrationStreamDecoder& response) {
    ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, [path](const std::string& data) {
      return data.find("GET " + path + " HTTP/1.1") != std::string::npos;
    }));
    upstream_request_->encodeData(
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nx-destination-ip: 198.51.100.9\r\n\r\nOK", false);
    ASSERT_TRUE(response.waitForEndStream());
    EXPECT_EQ("200", response.headers().getStatusValue());
    EXPECT_THAT(response.headers(), ContainsHeader("x-destination-ip", "198.51.100.9"));
  }

  std::string waitForTunnelAccessLog(uint32_t entry = 0) {
    // Finish logging on the workers before firing the integration server's 50ms file flush timer.
    // waitForAccessLog() waits in real time and cannot advance a simulated flush timer itself.
    test_server_->waitForWorkerThreads();
    simTime().advanceTimeWait(std::chrono::milliseconds(50));
    return waitForAccessLog(log_path_, entry);
  }

  std::string log_path_;
};

TEST_F(InternalTunnelResponseStateIntegrationTest, ReusedTunnelKeepsItsDestinationAcrossRequests) {
  ASSERT_NO_FATAL_FAILURE(initializeTunnel());
  default_request_headers_.setPath("/first");
  auto first = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(acceptTunnel(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-destination-ip", "192.0.2.7"}}));
  ASSERT_NO_FATAL_FAILURE(respondToRequest("/first", *first));
  EXPECT_EQ("192.0.2.7|198.51.100.9", waitForTunnelAccessLog());

  // A second application request travels on the existing CONNECT stream; the tunnel sends no new
  // headers.
  default_request_headers_.setPath("/second");
  auto second = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(respondToRequest("/second", *second));
  EXPECT_EQ("192.0.2.7|198.51.100.9", waitForTunnelAccessLog(1));
  cleanupUpstreamAndDownstream();
}

TEST_F(InternalTunnelResponseStateIntegrationTest, DisabledPublicationDoesNotUseApplicationHeader) {
  ASSERT_NO_FATAL_FAILURE(initializeTunnel(false));
  default_request_headers_.setPath("/disabled");
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(acceptTunnel(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-destination-ip", "192.0.2.7"}}));
  ASSERT_NO_FATAL_FAILURE(respondToRequest("/disabled", *response));
  EXPECT_EQ("-|198.51.100.9", waitForTunnelAccessLog());
  cleanupUpstreamAndDownstream();
}

TEST_F(InternalTunnelResponseStateIntegrationTest, MissingTunnelHeaderDoesNotUseApplicationHeader) {
  ASSERT_NO_FATAL_FAILURE(initializeTunnel());
  default_request_headers_.setPath("/missing");
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(acceptTunnel(Http::TestResponseHeaderMapImpl{{":status", "200"}}));
  ASSERT_NO_FATAL_FAILURE(respondToRequest("/missing", *response));
  EXPECT_EQ("-|198.51.100.9", waitForTunnelAccessLog());
  cleanupUpstreamAndDownstream();
}

TEST_F(InternalTunnelResponseStateIntegrationTest, PeriodicAndFinalLogsReadTheSameTunnel) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_access_log_options()->mutable_access_log_flush_interval()->set_seconds(1);
      });
  ASSERT_NO_FATAL_FAILURE(initializeTunnel());
  default_request_headers_.setPath("/periodic");
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(acceptTunnel(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-destination-ip", "192.0.2.7"}}));
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, [](const std::string& data) {
    return data.find("GET /periodic HTTP/1.1") != std::string::npos;
  }));
  simTime().advanceTimeWait(std::chrono::seconds(1));
  EXPECT_EQ("192.0.2.7|-", waitForTunnelAccessLog());
  ASSERT_NO_FATAL_FAILURE(respondToRequest("/periodic", *response));
  EXPECT_EQ("192.0.2.7|198.51.100.9", waitForTunnelAccessLog(1));
  cleanupUpstreamAndDownstream();
}

TEST_F(InternalTunnelResponseStateIntegrationTest, FailedTunnelDoesNotPublishItsHeader) {
  ASSERT_NO_FATAL_FAILURE(initializeTunnel());
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_NO_FATAL_FAILURE(acceptTunnel(
      Http::TestResponseHeaderMapImpl{{":status", "503"}, {"x-destination-ip", "192.0.2.7"}}));
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("-|-", waitForTunnelAccessLog());
  cleanupUpstreamAndDownstream();
}

// An HTTP listener routes to an internal listener whose tcp_proxy tunnels the bytes to the fake
// upstream over HTTP CONNECT. Verifies that the reason the internal listener closes the connection
// is reported to the HTTP router instead of a bare connection termination.
class InternalListenerCloseDetailsIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  InternalListenerCloseDetailsIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
  }

  void initialize() override {
    useAccessLog("%RESPONSE_CODE% %RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS% "
                 "%UPSTREAM_TRANSPORT_FAILURE_REASON%");
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* bootstrap_extension = bootstrap.add_bootstrap_extensions();
      bootstrap_extension->set_name("envoy.bootstrap.internal_listener");
      envoy::extensions::bootstrap::internal_listener::v3::InternalListener
          internal_listener_config;
      std::ignore = bootstrap_extension->mutable_typed_config()->PackFrom(internal_listener_config);

      // The cluster of the HTTP route, which points to the internal listener.
      auto* internal_cluster = bootstrap.mutable_static_resources()->add_clusters();
      internal_cluster->set_name("cluster_internal");
      if (internal_cluster_http2_) {
        ConfigHelper::setHttp2(*internal_cluster);
      }
      auto* load_assignment = internal_cluster->mutable_load_assignment();
      load_assignment->set_cluster_name("cluster_internal");
      load_assignment->add_endpoints()
          ->add_lb_endpoints()
          ->mutable_endpoint()
          ->mutable_address()
          ->mutable_envoy_internal_address()
          ->set_server_listener_name("internal_listener");

      // The internal listener tunnels the bytes to cluster_0 (the fake upstream) over CONNECT.
      auto* internal_listener = bootstrap.mutable_static_resources()->add_listeners();
      internal_listener->set_name("internal_listener");
      internal_listener->mutable_internal_listener();
      auto* internal_filter = internal_listener->add_filter_chains()->add_filters();
      internal_filter->set_name("tcp_proxy");
      envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy tcp_proxy;
      tcp_proxy.set_cluster("cluster_0");
      tcp_proxy.set_stat_prefix("tcp_proxy_internal");
      if (max_connect_attempts_ > 1) {
        tcp_proxy.mutable_max_connect_attempts()->set_value(max_connect_attempts_);
      }
      tcp_proxy.mutable_tunneling_config()->set_hostname("host.example.com:443");
      std::ignore = internal_filter->mutable_typed_config()->PackFrom(tcp_proxy);
    });
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          hcm.mutable_route_config()
              ->mutable_virtual_hosts(0)
              ->mutable_routes(0)
              ->mutable_route()
              ->set_cluster("cluster_internal");
        });
    HttpIntegrationTest::initialize();
  }

  // Sends a request, and has the fake upstream reject the CONNECT request of the internal
  // listener's tcp_proxy with the given status. Returns the access log entry of the request.
  std::string rejectTunnel(Http::Code status) {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

    EXPECT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    EXPECT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    EXPECT_TRUE(upstream_request_->waitForHeadersComplete());
    EXPECT_EQ("CONNECT", upstream_request_->headers().getMethodValue());
    upstream_request_->encodeHeaders(
        Http::TestResponseHeaderMapImpl{{":status", std::to_string(enumToInt(status))}}, false);
    // tcp_proxy resets the rejected CONNECT stream. Wait for the fake upstream to process the reset
    // before the stream can be destroyed, as the fake upstream runs on its own thread.
    EXPECT_TRUE(upstream_request_->waitForReset());

    return waitForResponseAndAccessLog(*response);
  }

  std::string waitForResponseAndAccessLog(IntegrationStreamDecoder& response) {
    EXPECT_TRUE(response.waitForEndStream());
    EXPECT_EQ("503", response.headers().getStatusValue());
    codec_client_->close();
    return waitForAccessLog(access_log_name_);
  }

  bool internal_cluster_http2_{false};
  uint32_t max_connect_attempts_{1};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, InternalListenerCloseDetailsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The upstream rejects the CONNECT request: tcp_proxy records the response status as the upstream
// transport failure reason and closes the connection with an initialization failure.
TEST_P(InternalListenerCloseDetailsIntegrationTest, TunnelRejectionReachesRouter) {
  initialize();
  // tcp_proxy closes the internal connection with an initialization failure reason, here
  // UpstreamFailureReason::ConnectFailed (0).
  const std::string close_details =
      absl::StrCat("internal_listener_close:",
                   StreamInfo::LocalCloseReasons::get().TcpProxyInitializationFailure,
                   "0|internal_listener_upstream_failure:tunnel_response:403");
  EXPECT_THAT(rejectTunnel(Http::Code::Forbidden),
              testing::HasSubstr(absl::StrCat(
                  "503 UC upstream_reset_before_response_started{connection_termination|",
                  close_details, "} ", close_details)));
}

// Same as TunnelRejectionReachesRouter, but using HTTP/2 between the router and the internal
// listener, exercising the HTTP/2 client codec reset path end-to-end.
TEST_P(InternalListenerCloseDetailsIntegrationTest, TunnelRejectionReachesRouterHttp2) {
  internal_cluster_http2_ = true;
  initialize();
  const std::string close_details =
      absl::StrCat("internal_listener_close:",
                   StreamInfo::LocalCloseReasons::get().TcpProxyInitializationFailure,
                   "0|internal_listener_upstream_failure:tunnel_response:403");
  EXPECT_THAT(rejectTunnel(Http::Code::Forbidden),
              testing::HasSubstr(absl::StrCat(
                  "503 UC upstream_reset_before_response_started{connection_termination|",
                  close_details, "} ", close_details)));
}

TEST_P(InternalListenerCloseDetailsIntegrationTest, PropagationDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.internal_listener_propagate_close_details", "false");
  initialize();
  EXPECT_THAT(rejectTunnel(Http::Code::Forbidden),
              testing::HasSubstr("503 UC upstream_reset_before_response_started{connection_"
                                 "termination} -"));
}

// When the CONNECT tunnel is established and then closed mid-request before response headers, the
// router does not receive TcpProxyInitializationFailure, distinguishing it from a refused tunnel.
TEST_P(InternalListenerCloseDetailsIntegrationTest,
       EstablishedTunnelClosedMidRequestHasNoInitFailure) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  EXPECT_EQ("CONNECT", upstream_request_->headers().getMethodValue());

  // Accept the CONNECT tunnel, wait for the inner HTTP request bytes, then reset the tunnel.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  ASSERT_TRUE(upstream_request_->waitForData(
      *dispatcher_, [](const std::string& data) { return absl::StrContains(data, "GET /"); }));
  upstream_request_->encodeResetStream();

  const std::string log = waitForResponseAndAccessLog(*response);
  EXPECT_THAT(log, testing::HasSubstr(
                       "503 UC upstream_reset_before_response_started{connection_termination} -"));
  EXPECT_THAT(log, testing::Not(testing::HasSubstr("tcp_initializion_failure")));
}

// When attempt 1 fails with a CONNECT rejection, retry attempt 2 connects, and the established
// tunnel later closes mid-request, the stale failure reason from attempt 1 is not reported.
TEST_P(InternalListenerCloseDetailsIntegrationTest,
       ConnectRetrySuccessThenCloseClearsStaleFailureReason) {
  max_connect_attempts_ = 2;
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));

  // Attempt 1: reject the CONNECT request with 403.
  FakeStreamPtr attempt1;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt1));
  ASSERT_TRUE(attempt1->waitForHeadersComplete());
  EXPECT_EQ("CONNECT", attempt1->headers().getMethodValue());
  attempt1->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "403"}}, false);
  ASSERT_TRUE(attempt1->waitForReset());

  // Attempt 2: accept the CONNECT request, receive the inner HTTP request, then close the tunnel.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  EXPECT_EQ("CONNECT", upstream_request_->headers().getMethodValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  ASSERT_TRUE(upstream_request_->waitForData(
      *dispatcher_, [](const std::string& data) { return absl::StrContains(data, "GET /"); }));
  upstream_request_->encodeResetStream();

  const std::string log = waitForResponseAndAccessLog(*response);
  EXPECT_THAT(log, testing::HasSubstr(
                       "503 UC upstream_reset_before_response_started{connection_termination} -"));
  EXPECT_THAT(log, testing::Not(testing::HasSubstr("tunnel_response:403")));
  EXPECT_THAT(log, testing::Not(testing::HasSubstr("tcp_initializion_failure")));
}

} // namespace
} // namespace Envoy
