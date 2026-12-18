#include "envoy/config/bootstrap/v3/bootstrap.pb.h"

#include "test/integration/http_integration.h"
#include "test/integration/http_protocol_integration.h"

#include "contrib/envoy/extensions/upstreams/http/tcp/golang/v3alpha/golang.pb.h"

namespace Envoy {
namespace {

class GolangBridgeIntegrationTest : public HttpProtocolIntegrationTest {
public:
  GolangBridgeIntegrationTest() { enableHalfClose(true); }

  std::string genSoPath() {
    return TestEnvironment::substitute(
        "{{ test_rundir }}/contrib/golang/upstreams/http/tcp/test/test_data/bridges.so");
  }

  void initialize() override {
    config_helper_.addConfigModifier(
        [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          hcm.mutable_delayed_close_timeout()->set_seconds(1);
          hcm.mutable_stream_idle_timeout()->set_seconds(5);

          auto* route_config = hcm.mutable_route_config();
          ASSERT_EQ(1, route_config->virtual_hosts_size());
          route_config->mutable_virtual_hosts(0)->clear_domains();
          route_config->mutable_virtual_hosts(0)->add_domains("*");
        });
    HttpIntegrationTest::initialize();
  }

  void initializeConfig(const std::string& bridge_name, const std::string& plugin_config = "") {
    config_helper_.addConfigModifier(
        [this, bridge_name, plugin_config](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
          cluster->mutable_upstream_config()->set_name("envoy.upstreams.http.tcp.golang");
          cluster->mutable_upstream_config()->mutable_typed_config()->set_type_url(
              "type.googleapis.com/envoy.extensions.upstreams.http.tcp.golang.v3alpha.Config");

          envoy::extensions::upstreams::http::tcp::golang::v3alpha::Config proto_config;
          proto_config.set_library_id(bridge_name);
          proto_config.set_library_path(genSoPath());
          proto_config.set_plugin_name(bridge_name);

          std::ignore =
              cluster->mutable_upstream_config()->mutable_typed_config()->PackFrom(proto_config);
        });

    initialize();
  }

  void setUpConnection(bool header_only_request = false) {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto encoder_decoder = codec_client_->startRequest(request_headers_, header_only_request);
    request_encoder_ = &encoder_decoder.first;
    response_ = std::move(encoder_decoder.second);
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_raw_upstream_connection_));
  }

  // Starts a request whose plugin queues LARGE_REQUEST_BYTES for the upstream and ends the response
  // on the upstream's first reply. The fake upstream reads nothing from the moment it accepts the
  // connection until the test enables reads, so most of the request is still queued in Envoy when
  // the response ends and the bridge is destroyed. Claiming the connection would otherwise enable
  // reads, and the fake upstream could read the whole request before a later readDisable.
  void startStalledLargeRequest(IntegrationStreamDecoderPtr& response,
                                FakeRawConnectionPtr& upstream_connection) {
    initializeConfig(LARGE_REQUEST);
    fake_upstreams_[0]->setDisableAllAndDoNotEnable(true);
    codec_client_ = makeHttpConnection(lookupPort("http"));
    response = codec_client_->makeHeaderOnlyRequest(request_headers_);
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(upstream_connection));
    ASSERT_TRUE(upstream_connection->write("reply"));
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  static constexpr uint32_t LARGE_REQUEST_BYTES = 8 * 1024 * 1024;

  // msg for golang bridge test
  const std::string data_to_upstream_{"data-to-upstream-value"};
  const std::string panic_msg_{"error happened in golang http-tcp bridge\r\n"};

  Http::TestRequestHeaderMapImpl request_headers_{{":method", "POST"},
                                                  {":authority", "golang.bridge.com:80"},
                                                  {":path", "/"},
                                                  {"data-to-upstream", data_to_upstream_}};

  FakeRawConnectionPtr fake_raw_upstream_connection_;
  IntegrationStreamDecoderPtr response_;

  // golang bridge names
  const std::string STREAMING{"streaming"};
  const std::string BUFFERED{"buffered"};
  const std::string ADD_DATA{"add_data"};
  const std::string LOCAL_REPLY{"local_reply"};
  const std::string HEADER_OP{"header_op"};
  const std::string PROPERTY{"property"};
  const std::string PANIC{"panic"};
  const std::string SELF_HALF_CLOSE{"self_half_close"};
  const std::string LARGE_REQUEST{"large_request"};
};

// TODO(duxin40): add test for HTTP2.
INSTANTIATE_TEST_SUITE_P(HttpAndIpVersions, GolangBridgeIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecType::HTTP1}, {Http::CodecType::HTTP1})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(GolangBridgeIntegrationTest, Streaming) {

  initializeConfig(STREAMING);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", false);

  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch("streaming-http-to-tcp:http_data-1")));
  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-1"));

  codec_client_->sendData(*request_encoder_, "http_data-2", false);
  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch("streaming-http-to-tcp:http_data-2")));
  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-2-end", false));

  std::string expected_resp_body = "streaming-tcp-to-http:tcp_resp-1tcp_resp-2-end";
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, Buffered) {

  initializeConfig(BUFFERED);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", false);
  codec_client_->sendData(*request_encoder_, "http_data-2", true);

  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch("buffered-http-to-tcp:http_data-1http_data-2")));

  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-1", false));
  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-2-end", false));

  std::string expected_resp_body = "buffered-tcp-to-http:tcp_resp-1tcp_resp-2-end";
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, ADD_DATA_Encode_Headers) {

  initializeConfig(ADD_DATA);
  setUpConnection(true);

  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch(data_to_upstream_.c_str())));

  cleanupUpstreamAndDownstream();
}

TEST_P(GolangBridgeIntegrationTest, LOCAL_REPLY_Encode_Headers) {

  initializeConfig(LOCAL_REPLY);
  setUpConnection(true);

  std::string expected_resp_body = "local_reply-http-to-tcp-encode_headers";
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, LOCAL_REPLY_Encode_Data) {

  initializeConfig(LOCAL_REPLY);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "please-local-reply", false);

  std::string expected_resp_body = "local_reply-http-to-tcp-encode_data";
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, HEADER_OP) {

  initializeConfig(HEADER_OP);
  setUpConnection(true);

  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(FakeRawConnection::waitForInexactMatch(
      "header_op-http-to-tcp-encode_headers-golang.bridge.com:80")));

  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-1", false));

  response_->waitForHeaders();
  EXPECT_EQ("202", response_->headers().getStatusValue());
}

TEST_P(GolangBridgeIntegrationTest, PROPERTY) {

  initializeConfig(PROPERTY);
  setUpConnection(true);

  std::string expected_resp_body = "property-http-to-tcp-encode_headers-route_config_0-cluster_0";
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, PANIC_Encode_Headers) {

  initializeConfig(PANIC);
  setUpConnection(true);

  std::string expected_resp_body = panic_msg_;
  response_->waitForBodyData(panic_msg_.size());
  EXPECT_EQ(panic_msg_, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, PANIC_Encode_Data) {

  initializeConfig(PANIC);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", true);

  std::string expected_resp_body = panic_msg_;
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, PANIC_On_Upstream_Data) {

  initializeConfig(PANIC);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", false);
  ASSERT_TRUE(fake_raw_upstream_connection_->write("tcp_resp-1", false));

  std::string expected_resp_body = panic_msg_;
  response_->waitForBodyData(expected_resp_body.size());
  EXPECT_EQ(expected_resp_body, response_->body());
}

TEST_P(GolangBridgeIntegrationTest, SELF_HALF_CLOSE) {

  initializeConfig(SELF_HALF_CLOSE);
  setUpConnection();

  // Send an end stream. This should result in half close upstream.
  codec_client_->sendData(*request_encoder_, "", true);
  ASSERT_TRUE(fake_raw_upstream_connection_->waitForHalfClose());

  // Now send a FIN from upstream. This should result in clean shutdown downstream.
  ASSERT_TRUE(fake_raw_upstream_connection_->close());
  ASSERT_TRUE(response_->waitForEndStream());
}

// The streaming plugin ends each response on the first upstream reply that holds "end", while the
// upstream connection stays open, so the router finishes both requests without a reset. The bridge
// used to return that connection to the pool, so the second request met an upstream that still held
// the first exchange. Each request now gets an upstream connection of its own, which Envoy closes
// when the request ends, with no request still active on it.
TEST_P(GolangBridgeIntegrationTest, EachRequestUsesItsOwnUpstreamConnection) {
  initializeConfig(STREAMING);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  for (const std::string reply : {"first_reply_end", "second_reply_end"}) {
    auto response = codec_client_->makeRequestWithBody(request_headers_, "request");
    FakeRawConnectionPtr upstream_connection;
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(upstream_connection));
    ASSERT_TRUE(upstream_connection->waitForData(
        FakeRawConnection::waitForInexactMatch("streaming-http-to-tcp:request")));
    ASSERT_TRUE(upstream_connection->write(reply));
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("streaming-tcp-to-http:" + reply, response->body());
    // The fake upstream enables half-close, so it sees Envoy's close as a half-close.
    ASSERT_TRUE(upstream_connection->waitForHalfClose());
  }
  ASSERT_NO_FATAL_FAILURE(
      test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy_local", testing::Eq(2)));
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
  EXPECT_EQ(
      0,
      test_server_->counter("cluster.cluster_0.upstream_cx_destroy_local_with_active_rq")->value());
}

// The upstream resets the connection before it replies, since a FIN would reach the plugin as the
// end of its data. The router resets the request inside the pool's close callback and destroys the
// bridge there, where the connection already reports Closed. The reply and the counters show the
// reset. The test guards that path against a regression, and it passes on the base too.
TEST_P(GolangBridgeIntegrationTest, UpstreamCloseBeforeTheReplyResetsTheRequest) {
  initializeConfig(STREAMING);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", true);
  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch("streaming-http-to-tcp:http_data-1")));
  ASSERT_TRUE(fake_raw_upstream_connection_->close(Network::ConnectionCloseType::AbortReset));
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_EQ("503", response_->headers().getStatusValue());
  ASSERT_NO_FATAL_FAILURE(test_server_->waitForCounter(
      "cluster.cluster_0.upstream_cx_destroy_remote_with_active_rq", testing::Eq(1)));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy_local")->value());
}

// The response ends while most of the request is still queued in Envoy. Envoy keeps the connection
// until all of it is written, so the upstream reads the whole request before the half-close
// instead of a cut one, and the drained connection still holds its request when it closes.
TEST_P(GolangBridgeIntegrationTest, ReplyBeforeTheUpstreamReadsTheRequestDeliversItWhole) {
  IntegrationStreamDecoderPtr response;
  FakeRawConnectionPtr upstream_connection;
  ASSERT_NO_FATAL_FAILURE(startStalledLargeRequest(response, upstream_connection));
  ASSERT_TRUE(upstream_connection->readDisable(false));
  std::string request;
  ASSERT_TRUE(upstream_connection->waitForData(
      FakeRawConnection::waitForAtLeastBytes(LARGE_REQUEST_BYTES), &request));
  EXPECT_EQ(LARGE_REQUEST_BYTES, request.size());
  EXPECT_EQ(std::string::npos, request.find_first_not_of('x'));
  ASSERT_TRUE(upstream_connection->waitForHalfClose());
  ASSERT_NO_FATAL_FAILURE(test_server_->waitForCounter(
      "cluster.cluster_0.upstream_cx_destroy_local_with_active_rq", testing::Eq(1)));
}

// An upstream that reads nothing for longer than the drain's one-second bound sees Envoy reset the
// connection, rather than the bridge holding the connection and the queued request for ever. The
// fake upstream only notices the reset once it reads again, so the test waits for Envoy to close
// the connection and then enables reads.
TEST_P(GolangBridgeIntegrationTest, StalledUpstreamDrainIsReset) {
  IntegrationStreamDecoderPtr response;
  FakeRawConnectionPtr upstream_connection;
  ASSERT_NO_FATAL_FAILURE(startStalledLargeRequest(response, upstream_connection));
  ASSERT_NO_FATAL_FAILURE(test_server_->waitForCounter(
      "cluster.cluster_0.upstream_cx_destroy_local_with_active_rq", testing::Eq(1)));
  ASSERT_TRUE(upstream_connection->readDisable(false));
  ASSERT_TRUE(upstream_connection->waitForRstDisconnect());
}

// The downstream goes away while the upstream holds a request that is not whole, so Envoy resets
// the upstream connection rather than closing it with a FIN that would make the request look whole.
TEST_P(GolangBridgeIntegrationTest, DownstreamResetResetsTheUpstreamConnection) {
  initializeConfig(STREAMING);
  setUpConnection();

  codec_client_->sendData(*request_encoder_, "http_data-1", false);
  ASSERT_TRUE(fake_raw_upstream_connection_->waitForData(
      FakeRawConnection::waitForInexactMatch("streaming-http-to-tcp:http_data-1")));
  codec_client_->close();
  ASSERT_TRUE(fake_raw_upstream_connection_->waitForRstDisconnect());
}

// The fake upstream never reads, so the drain is still waiting when Envoy shuts down while the fake
// upstream is still up. The pool's teardown then closes the connection, which must still reach and
// delete the drainer.
TEST_P(GolangBridgeIntegrationTest, DrainInProgressAtShutdownIsReaped) {
  IntegrationStreamDecoderPtr response;
  FakeRawConnectionPtr upstream_connection;
  ASSERT_NO_FATAL_FAILURE(startStalledLargeRequest(response, upstream_connection));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy_local")->value());
  codec_client_->close();
  test_server_.reset();
}

} // namespace
} // namespace Envoy
