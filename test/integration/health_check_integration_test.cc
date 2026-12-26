#include <algorithm>
#include <memory>
#include <optional>

#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"
#include "envoy/type/v3/range.pb.h"

#include "source/common/common/hex.h"
#include "source/common/network/socket_impl.h"
#include "source/common/network/utility.h"
#include "source/common/upstream/health_discovery_service.h"
#include "source/common/upstream/multi_health_checker.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/common/http/http2/http2_frame.h"
#include "test/common/upstream/utility.h"
#include "test/config/v2_link_hacks.h"
#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace {

// Integration tests for active health checking.
// The tests fetch the cluster configuration using CDS in order to actively start health
// checking after Envoy and the hosts are initialized.
class HealthCheckIntegrationTestBase : public HttpIntegrationTest {
public:
  HealthCheckIntegrationTestBase(Network::Address::IpVersion ip_version,
                                 Http::CodecType upstream_protocol = Http::CodecType::HTTP2)
      : HttpIntegrationTest(Http::CodecType::HTTP2, ip_version,
                            ConfigHelper::discoveredClustersBootstrap("GRPC")),
        ip_version_(ip_version), upstream_protocol_(upstream_protocol) {}

  // Per-cluster information including the fake connection and stream.
  struct ClusterData {
    const std::string name_;
    envoy::config::cluster::v3::Cluster cluster_;
    FakeUpstreamPtr host_upstream_;
    FakeStreamPtr host_stream_;
    FakeHttpConnectionPtr host_fake_connection_;
    FakeRawConnectionPtr host_fake_raw_connection_;
    FakeUpstreamPtr external_host_upstream_;
    FakeStreamPtr external_host_stream_;
    FakeHttpConnectionPtr external_host_fake_connection_;
    FakeRawConnectionPtr external_host_fake_raw_connection_;

    ClusterData(const std::string name) : name_(name) {}
  };

  void initialize() override {
    // The endpoints and their configuration is received as part of a CDS response, and not
    // statically defined clusters with active health-checking because in an integration test the
    // hosts will be able to reply to the health-check requests only after the tests framework
    // initialization has finished. This follows the same initialization procedure that is executed
    // in the CDS integration tests.

    use_lds_ = false;
    // Controls how many fake_upstreams_.emplace_back(new FakeUpstream) will happen in
    // BaseIntegrationTest::createUpstreams() (which is part of initialize()).
    // Make sure this number matches the size of the 'clusters' repeated field in the bootstrap
    // config that you use!
    setUpstreamCount(1);                         // the CDS cluster
    setUpstreamProtocol(Http::CodecType::HTTP2); // CDS uses gRPC uses HTTP2.

    // HttpIntegrationTest::initialize() does many things:
    // 1) It appends to fake_upstreams_ as many as you asked for via setUpstreamCount().
    // 2) It updates your bootstrap config with the ports your fake upstreams are actually listening
    //    on (since you're supposed to leave them as 0).
    // 3) It creates and starts an IntegrationTestServer - the thing that wraps the almost-actual
    //    Envoy used in the tests.
    // 4) Bringing up the server usually entails waiting to ensure that any listeners specified in
    //    the bootstrap config have come up, and registering them in a port map (see lookupPort()).
    //    However, this test needs to defer all of that to later.
    defer_listener_finalization_ = true;
    HttpIntegrationTest::initialize();

    // Let Envoy establish its connection to the CDS server.
    acceptXdsConnection();

    // Expect 1 for the statically specified CDS server.
    test_server_->waitForGauge("cluster_manager.active_clusters", Ge(1));

    registerTestServerPorts({"http"});

    // Create the regular (i.e. not an xDS server) upstreams. We create them manually here after
    // initialize() because finalize() expects all fake_upstreams_ to correspond to a static
    // cluster in the bootstrap config - which we don't want since we're using dynamic CDS.
    for (auto& cluster : clusters_) {
      auto config = upstreamConfig();
      config.upstream_protocol_ = upstream_protocol_;
      // A TLS host upstream is needed to exercise ALPN negotiation; createUpstreamTlsContext()
      // offers the ALPN identifier matching `config.upstream_protocol_`.
      cluster.host_upstream_ =
          host_upstream_tls_ ? std::make_unique<FakeUpstream>(createUpstreamTlsContext(config), 0,
                                                              version_, config)
                             : std::make_unique<FakeUpstream>(0, version_, config);
      cluster.external_host_upstream_ = std::make_unique<FakeUpstream>(0, version_, config);
      cluster.cluster_ = ConfigHelper::buildStaticCluster(
          cluster.name_, cluster.host_upstream_->localAddress()->ip()->port(),
          Network::Test::getLoopbackAddressString(ip_version_));
    }
  }

  void acceptXdsConnection() {
    AssertionResult result = // xds_connection_ is filled with the new FakeHttpConnection.
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result, result.message());
    xds_stream_->startGrpcStream();
  }

  // Closes the connections to the fake hosts.
  void cleanupHostConnections() {
    for (auto& cluster : clusters_) {
      auto& host_fake_connection = cluster.host_fake_connection_;
      if (host_fake_connection != nullptr) {
        AssertionResult result = host_fake_connection->close();
        RELEASE_ASSERT(result, result.message());
        result = host_fake_connection->waitForDisconnect();
        RELEASE_ASSERT(result, result.message());
      }
    }
  }

  // Adds an active health check specifier to the given cluster.
  envoy::config::core::v3::HealthCheck*
  addHealthCheck(envoy::config::cluster::v3::Cluster& cluster) {
    // Add general health check specifier to the cluster.
    auto* health_check = cluster.add_health_checks();
    health_check->mutable_timeout()->set_seconds(30);
    health_check->mutable_interval()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(100));
    health_check->mutable_no_traffic_interval()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(100));
    health_check->mutable_unhealthy_threshold()->set_value(1);
    health_check->mutable_healthy_threshold()->set_value(1);
    return health_check;
  }

  // Adds an upstream TLS transport socket to `cluster`, offering `alpn_protocols` on the handshake.
  void addUpstreamTls(envoy::config::cluster::v3::Cluster& cluster,
                      const std::vector<std::string>& alpn_protocols) {
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
    // The test certs are for *.lyft.com, so make sure SNI matches.
    tls_context.set_sni("foo.lyft.com");
    tls_context.mutable_common_tls_context()
        ->mutable_validation_context()
        ->mutable_trusted_ca()
        ->set_filename(
            TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcacert.pem"));
    for (const auto& alpn : alpn_protocols) {
      tls_context.mutable_common_tls_context()->add_alpn_protocols(alpn);
    }
    cluster.mutable_transport_socket()->set_name("envoy.transport_sockets.tls");
    std::ignore = cluster.mutable_transport_socket()->mutable_typed_config()->PackFrom(tls_context);
  }

  // The number of clusters and their names must match the clusters in the CDS integration test
  // configuration.
  static constexpr size_t clusters_num_ = 2;
  std::array<ClusterData, clusters_num_> clusters_{{{"cluster_1"}, {"cluster_2"}}};
  Network::Address::IpVersion ip_version_;
  Http::CodecType upstream_protocol_;
  // Whether the health checked host upstreams terminate TLS.
  bool host_upstream_tls_{false};
};

struct HttpHealthCheckIntegrationTestParams {
  Network::Address::IpVersion ip_version;
  Http::CodecType upstream_protocol;
};

class HttpHealthCheckIntegrationTestBase
    : public testing::TestWithParam<HttpHealthCheckIntegrationTestParams>,
      public HealthCheckIntegrationTestBase {
public:
  HttpHealthCheckIntegrationTestBase()
      : HealthCheckIntegrationTestBase(GetParam().ip_version, GetParam().upstream_protocol) {}

  // Returns the 4 combinations for testing:
  // [HTTP1, HTTP2] x [IPv4, IPv6]
  static std::vector<HttpHealthCheckIntegrationTestParams>
  getHttpHealthCheckIntegrationTestParams() {
    std::vector<HttpHealthCheckIntegrationTestParams> ret;

    for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
      for (auto upstream_protocol : {Http::CodecType::HTTP1, Http::CodecType::HTTP2}) {
        ret.push_back(HttpHealthCheckIntegrationTestParams{ip_version, upstream_protocol});
      }
    }
    return ret;
  }

  static std::string httpHealthCheckTestParamsToString(
      const ::testing::TestParamInfo<HttpHealthCheckIntegrationTestParams>& params) {
    return absl::StrCat(
        (params.param.ip_version == Network::Address::IpVersion::v4 ? "IPv4_" : "IPv6_"),
        (params.param.upstream_protocol == Http::CodecType::HTTP2 ? "Http2Upstream"
                                                                  : "HttpUpstream"));
  }

  void TearDown() override {
    cleanupHostConnections();
    cleanUpXdsConnection();
  }

  // Adds a HTTP active health check specifier to the given cluster, and waits for the first health
  // check probe to be received.
  void initHttpHealthCheck(uint32_t cluster_idx, int unhealthy_threshold = 1,
                           std::unique_ptr<envoy::type::v3::Int64Range> retriable_range = nullptr) {
    const envoy::type::v3::CodecClientType codec_client_type =
        (Http::CodecType::HTTP1 == upstream_protocol_) ? envoy::type::v3::CodecClientType::HTTP1
                                                       : envoy::type::v3::CodecClientType::HTTP2;

    auto& cluster_data = clusters_[cluster_idx];
    auto* health_check = addHealthCheck(cluster_data.cluster_);
    health_check->mutable_http_health_check()->set_path("/healthcheck");
    health_check->mutable_http_health_check()->set_codec_client_type(codec_client_type);
    health_check->mutable_unhealthy_threshold()->set_value(unhealthy_threshold);
    if (retriable_range != nullptr) {
      auto* range = health_check->mutable_http_health_check()->add_retriable_statuses();
      range->set_start(retriable_range->start());
      range->set_end(retriable_range->end());
    }

    // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");

    // Wait for upstream to receive health check request.
    ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
        *dispatcher_, cluster_data.host_fake_connection_));
    ASSERT_TRUE(cluster_data.host_fake_connection_->waitForNewStream(*dispatcher_,
                                                                     cluster_data.host_stream_));
    ASSERT_TRUE(cluster_data.host_stream_->waitForEndStream(*dispatcher_));

    EXPECT_EQ(cluster_data.host_stream_->headers().getPathValue(), "/healthcheck");
    EXPECT_EQ(cluster_data.host_stream_->headers().getMethodValue(), "GET");
    EXPECT_EQ(cluster_data.host_stream_->headers().getHostValue(), cluster_data.name_);
  }
};

class HttpHealthCheckIntegrationTest : public Event::TestUsingSimulatedTime,
                                       public HttpHealthCheckIntegrationTestBase {};

INSTANTIATE_TEST_SUITE_P(
    IpHttpVersions, HttpHealthCheckIntegrationTest,
    testing::ValuesIn(HttpHealthCheckIntegrationTest::getHttpHealthCheckIntegrationTestParams()),
    HttpHealthCheckIntegrationTest::httpHealthCheckTestParamsToString);

class RealTimeHttpHealthCheckIntegrationTest : public HttpHealthCheckIntegrationTestBase {};

INSTANTIATE_TEST_SUITE_P(
    IpHttpVersions, RealTimeHttpHealthCheckIntegrationTest,
    testing::ValuesIn(HttpHealthCheckIntegrationTest::getHttpHealthCheckIntegrationTestParams()),
    HttpHealthCheckIntegrationTest::httpHealthCheckTestParamsToString);

// Tests that a healthy endpoint returns a valid HTTP health check response.
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointHealthyHttp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initHttpHealthCheck(cluster_idx);

  // Endpoint responds with healthy status to the health check.
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(1024, true);

  // Verify that Envoy detected the health check response.
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that an unhealthy endpoint returns a valid HTTP health check response.
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointUnhealthyHttp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initHttpHealthCheck(cluster_idx);

  // Endpoint responds to the health check with unhealthy status.
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(1024, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that a retriable status response does not mark endpoint unhealthy until threshold is
// reached
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointUnhealthyThresholdHttp) {
  const uint32_t cluster_idx = 0;
  initialize();
  auto retriable_range = std::make_unique<envoy::type::v3::Int64Range>();
  retriable_range->set_start(400);
  retriable_range->set_end(401);
  initHttpHealthCheck(cluster_idx, 2, std::move(retriable_range));

  // Responds with healthy status.
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(0, true);

  // Wait for health check
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Eq(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());

  // Wait until the next attempt is made.
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(2));

  // Respond with retriable status
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "400"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(0, true);

  // Wait for second health check
  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_healthy")->value());

  // Wait until the next attempt is made.
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(3));

  // Respond with retriable status a second time, matching unhealthy threshold
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "400"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(0, true);

  // Wait for third health check
  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Eq(2));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(0));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());

  // Wait until the next attempt is made.
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(4));

  // Respond with healthy status again.
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(0, true);

  // Wait for fourth health check
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Eq(2));
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
}

// Tests that expected statuses takes precedence over retriable statuses
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointExpectedAndRetriablePrecedence) {
  const uint32_t cluster_idx = 0;
  initialize();
  auto retriable_range = std::make_unique<envoy::type::v3::Int64Range>();
  retriable_range->set_start(200);
  retriable_range->set_end(201);
  initHttpHealthCheck(cluster_idx, 2, std::move(retriable_range));

  // Responds with healthy status.
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  clusters_[cluster_idx].host_stream_->encodeData(0, true);

  // Wait for health check
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Eq(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
}

// Verify that immediate health check fail causes cluster exclusion.
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointImmediateHealthcheckFailHttp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initHttpHealthCheck(cluster_idx);

  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_excluded")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_healthy")->value());

  // Endpoint responds to the health check with unhealthy status and immediate health check failure.
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "503"},
                                      {"x-envoy-immediate-health-check-fail", "true"}},
      false);
  clusters_[cluster_idx].host_stream_->encodeData(1024, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.attempt")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_excluded", Eq(1));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_healthy")->value());

  // Wait until the next attempt is made.
  test_server_->waitForCounter("cluster.cluster_1.health_check.attempt", Eq(2));

  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);

  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  test_server_->waitForGauge("cluster.cluster_1.membership_excluded", Eq(0));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_healthy")->value());
}

// Tests that no HTTP health check response results in timeout and unhealthy endpoint.
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointTimeoutHttp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initHttpHealthCheck(cluster_idx);

  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  // Endpoint doesn't reply, and a healthcheck failure occurs (due to timeout).
  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that health checking gracefully handles a NO_ERROR GOAWAY from the upstream.
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointGoAway) {
  initialize();

  // GOAWAY doesn't exist in HTTP1.
  if (upstream_protocol_ == Http::CodecType::HTTP1) {
    return;
  }

  const uint32_t cluster_idx = 0;
  initHttpHealthCheck(cluster_idx);

  // Send a GOAWAY with NO_ERROR and then a 200. The health checker should allow the request
  // to finish despite the GOAWAY.
  clusters_[cluster_idx].host_fake_connection_->encodeGoAway();
  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForDisconnect());

  // Advance time to cause another health check.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(500));

  ASSERT_TRUE(clusters_[cluster_idx].host_upstream_->waitForHttpConnection(
      *dispatcher_, clusters_[cluster_idx].host_fake_connection_));
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);

  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(2));
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that health checking properly handles a GOAWAY with an error, followed
// by a reset. This test uses the real time system because it flakes with
// simulated time.
// The test goes through this sequence:
// 1) send a GOAWAY with a PROTOCOL_ERROR code from the upstream
// 2) waitForDisconnect on the health check connection
// 3) advance time to trigger another health check
// 4) wait for a new health check on a new connection.
//
// The flake was caused by the GOAWAY simultaneously causing the downstream
// health checker to close the connection (because of the GOAWAY) and the fake
// upstream to also close the connection (because of special handling for
// protocol errors). This meant that waitForDisconnect() could finish waiting
// before the health checker saw the GOAWAY and enabled the health check
// interval timer. This would cause simulated time to advance too early, and no
// followup health check would happen. Using real time solves this because then
// the ordering of advancing the time system and enabling the health check timer
// is inconsequential.
TEST_P(RealTimeHttpHealthCheckIntegrationTest, SingleEndpointGoAwayError) {
  initialize();

  // GOAWAY doesn't exist in HTTP1.
  if (upstream_protocol_ == Http::CodecType::HTTP1) {
    return;
  }

  const uint32_t cluster_idx = 0;
  initHttpHealthCheck(cluster_idx);

  // Send a GOAWAY with an error. The health checker should treat this as an
  // error and cancel the request.
  clusters_[cluster_idx].host_fake_connection_->encodeProtocolError();

  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForDisconnect());
  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());

  // Advance time to cause another health check.
  timeSystem().advanceTimeWait(std::chrono::milliseconds(500));

  ASSERT_TRUE(clusters_[cluster_idx].host_upstream_->waitForHttpConnection(
      *dispatcher_, clusters_[cluster_idx].host_fake_connection_));
  ASSERT_TRUE(clusters_[cluster_idx].host_fake_connection_->waitForNewStream(
      *dispatcher_, clusters_[cluster_idx].host_stream_));
  ASSERT_TRUE(clusters_[cluster_idx].host_stream_->waitForEndStream(*dispatcher_));

  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getPathValue(), "/healthcheck");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getMethodValue(), "GET");
  EXPECT_EQ(clusters_[cluster_idx].host_stream_->headers().getHostValue(),
            clusters_[cluster_idx].name_);

  clusters_[cluster_idx].host_stream_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

class TcpHealthCheckIntegrationTest : public Event::TestUsingSimulatedTime,
                                      public testing::TestWithParam<Network::Address::IpVersion>,
                                      public HealthCheckIntegrationTestBase {
public:
  TcpHealthCheckIntegrationTest() : HealthCheckIntegrationTestBase(GetParam()) {}

  void TearDown() override {
    cleanupHostConnections();
    cleanUpXdsConnection();
  }

  static bool dualStackAvailable() {
    const auto versions = TestEnvironment::getIpVersionsForTest();
    return std::find(versions.begin(), versions.end(), Network::Address::IpVersion::v4) !=
               versions.end() &&
           std::find(versions.begin(), versions.end(), Network::Address::IpVersion::v6) !=
               versions.end();
  }

  void setUpDualStackEndpointWithOnlyIpv6Listening(uint32_t cluster_idx) {
    auto& cluster_data = clusters_[cluster_idx];
    auto config = upstreamConfig();
    config.upstream_protocol_ = upstream_protocol_;
    uint32_t port = 0;
    // Hold the IPv4 loopback port with a bound socket that never listens, so the IPv4 attempt is
    // refused deterministically rather than reaching whatever else might listen on that port.
    // Retry with a new IPv6 port if the IPv4 one is already taken.
    for (int attempt = 0; attempt < 10 && ipv4_port_holder_ == nullptr; ++attempt) {
      cluster_data.host_upstream_ =
          std::make_unique<FakeUpstream>(0, Network::Address::IpVersion::v6, config);
      port = cluster_data.host_upstream_->localAddress()->ip()->port();
      const auto ipv4_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", port);
      auto socket = std::make_unique<Network::SocketImpl>(
          Network::Socket::Type::Stream, ipv4_address, nullptr, Network::SocketCreationOptions{});
      if (socket->bind(ipv4_address).return_value_ == 0) {
        ipv4_port_holder_ = std::move(socket);
      }
    }
    ASSERT_NE(nullptr, ipv4_port_holder_) << "could not reserve a matching IPv4 loopback port";
    cluster_data.cluster_ = ConfigHelper::buildStaticCluster(cluster_data.name_, port, "127.0.0.1");
    auto* endpoint = cluster_data.cluster_.mutable_load_assignment()
                         ->mutable_endpoints(0)
                         ->mutable_lb_endpoints(0)
                         ->mutable_endpoint();
    // buildStaticCluster() sets an explicit health check address, which wins over the endpoint's
    // address list.
    endpoint->mutable_health_check_config()->clear_address();
    auto* additional_address =
        endpoint->add_additional_addresses()->mutable_address()->mutable_socket_address();
    additional_address->set_address("::1");
    additional_address->set_port_value(port);
  }

  // Bound but not listening, so connections to it are refused. See
  // setUpDualStackEndpointWithOnlyIpv6Listening().
  Network::SocketPtr ipv4_port_holder_;

  // Adds a TCP active health check specifier to the given cluster, and waits for the first health
  // check probe to be received.
  void initTcpHealthCheck(uint32_t cluster_idx) {
    auto& cluster_data = clusters_[cluster_idx];
    auto health_check = addHealthCheck(cluster_data.cluster_);
    health_check->mutable_tcp_health_check()->mutable_send()->set_text("50696E67"); // "Ping"
    health_check->mutable_tcp_health_check()->add_receive()->set_text("506F6E67");  // "Pong"

    // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");

    // Wait for upstream to receive TCP HC request.
    ASSERT_TRUE(
        cluster_data.host_upstream_->waitForRawConnection(cluster_data.host_fake_raw_connection_));
    ASSERT_TRUE(cluster_data.host_fake_raw_connection_->waitForData(
        FakeRawConnection::waitForInexactMatch("Ping")));
  }

  void initProxyProtoHealthCheck(
      uint32_t cluster_idx, envoy::config::core::v3::ProxyProtocolConfig proxy_protocol_config,
      std::optional<Network::Address::IpVersion> expected_address_version = std::nullopt) {
    auto& cluster_data = clusters_[cluster_idx];
    auto health_check = addHealthCheck(cluster_data.cluster_);
    health_check->mutable_tcp_health_check()->mutable_send()->set_text("50696E67"); // "Ping"
    health_check->mutable_tcp_health_check()->add_receive()->set_text("506F6E67");  // "Pong"
    health_check->mutable_tcp_health_check()->mutable_proxy_protocol_config()->CopyFrom(
        proxy_protocol_config);

    // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");

    // Wait for upstream to receive TCP HC request.
    ASSERT_TRUE(
        cluster_data.host_upstream_->waitForRawConnection(cluster_data.host_fake_raw_connection_));
    if (proxy_protocol_config.version() ==
        envoy::config::core::v3::ProxyProtocolConfig_Version_V1) {
      ASSERT_TRUE(cluster_data.host_fake_raw_connection_->waitForData(
          [expected_address_version](const std::string& data) -> bool {
            const Network::Address::IpVersion version =
                expected_address_version.value_or(GetParam());
            if (version == Network::Address::IpVersion::v4) {
              return data.find("Ping") != std::string::npos &&
                     data.find("PROXY TCP4 127.0.0.1 127.0.0.1") != std::string::npos;
            }
            return data.find("Ping") != std::string::npos &&
                   data.find("PROXY TCP6 ::1 ::1") != std::string::npos;
          }));
    } else {
      // ProxyProtocol Signature + Local Command + "Ping"
      const char header[] = {0x0d, 0x0a, 0x0d, 0x0a, 0x00, 0x0d, 0x0a, 0x51, 0x55, 0x49,
                             0x54, 0x0a, 0x20, 0x00, 0x00, 0x00, 0x50, 0x69, 0x6e, 0x67};
      ASSERT_TRUE(cluster_data.host_fake_raw_connection_->waitForData(
          FakeRawConnection::waitForInexactMatch(std::string(header).c_str())));
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, TcpHealthCheckIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Tests that a healthy endpoint returns a valid TCP health check response.
TEST_P(TcpHealthCheckIntegrationTest, SingleEndpointHealthyTcp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initTcpHealthCheck(cluster_idx);

  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that an invalid response fails the health check.
TEST_P(TcpHealthCheckIntegrationTest, SingleEndpointWrongResponseTcp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initTcpHealthCheck(cluster_idx);

  // Send the wrong reply ("Pong" is expected).
  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Poong");
  RELEASE_ASSERT(result, result.message());

  // Envoy will wait until timeout occurs because no correct reply was received.
  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that a healthy endpoint returns a valid TCP health check response with ProxyProtocol.
TEST_P(TcpHealthCheckIntegrationTest, SingleEndpointHealthyTcpWithProxyProtocolV1) {
  envoy::config::core::v3::ProxyProtocolConfig proxy_protocol_config;
  proxy_protocol_config.set_version(envoy::config::core::v3::ProxyProtocolConfig_Version_V1);

  const uint32_t cluster_idx = 0;
  initialize();
  initProxyProtoHealthCheck(cluster_idx, proxy_protocol_config);

  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

TEST_P(TcpHealthCheckIntegrationTest, SingleEndpointHealthyTcpWithProxyProtocolV2) {
  envoy::config::core::v3::ProxyProtocolConfig proxy_protocol_config;
  proxy_protocol_config.set_version(envoy::config::core::v3::ProxyProtocolConfig_Version_V2);

  const uint32_t cluster_idx = 0;
  initialize();
  initProxyProtoHealthCheck(cluster_idx, proxy_protocol_config);

  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that no TCP health check response results in timeout and unhealthy endpoint.
TEST_P(TcpHealthCheckIntegrationTest, SingleEndpointTimeoutTcp) {
  const uint32_t cluster_idx = 0;
  initialize();
  initTcpHealthCheck(cluster_idx);

  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

TEST_P(TcpHealthCheckIntegrationTest, HappyEyeballsFallsBackToAdditionalAddress) {
  if (GetParam() != Network::Address::IpVersion::v4 || !dualStackAvailable()) {
    GTEST_SKIP() << "needs IPv4 and IPv6 loopback; runs once, in the IPv4 variant";
  }
  const uint32_t cluster_idx = 0;
  initialize();
  ASSERT_NO_FATAL_FAILURE(setUpDualStackEndpointWithOnlyIpv6Listening(cluster_idx));
  initTcpHealthCheck(cluster_idx);

  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  // The refused IPv4 attempt is absorbed by happy eyeballs; it is not a health check failure.
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  // Health check attempts are not upstream traffic and must not affect traffic-aware intervals.
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.upstream_cx_total")->value());
}

TEST_P(TcpHealthCheckIntegrationTest, HappyEyeballsProxyProtocolV1UsesWinningAddress) {
  if (GetParam() != Network::Address::IpVersion::v4 || !dualStackAvailable()) {
    GTEST_SKIP() << "needs IPv4 and IPv6 loopback; runs once, in the IPv4 variant";
  }
  const uint32_t cluster_idx = 0;
  initialize();
  ASSERT_NO_FATAL_FAILURE(setUpDualStackEndpointWithOnlyIpv6Listening(cluster_idx));

  envoy::config::core::v3::ProxyProtocolConfig proxy_protocol_config;
  proxy_protocol_config.set_version(envoy::config::core::v3::ProxyProtocolConfig_Version_V1);
  initProxyProtoHealthCheck(cluster_idx, proxy_protocol_config, Network::Address::IpVersion::v6);

  AssertionResult result = clusters_[cluster_idx].host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

class GrpcHealthCheckIntegrationTest : public Event::TestUsingSimulatedTime,
                                       public testing::TestWithParam<Network::Address::IpVersion>,
                                       public HealthCheckIntegrationTestBase {
public:
  GrpcHealthCheckIntegrationTest() : HealthCheckIntegrationTestBase(GetParam()) {}

  void TearDown() override {
    cleanupHostConnections();
    cleanUpXdsConnection();
  }

  // Adds a gRPC active health check specifier to the given cluster, and waits for the first health
  // check probe to be received.
  void initGrpcHealthCheck(uint32_t cluster_idx) {
    auto& cluster_data = clusters_[cluster_idx];
    auto health_check = addHealthCheck(cluster_data.cluster_);
    health_check->mutable_grpc_health_check();

    // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");

    // Wait for upstream to receive HC request.
    grpc::health::v1::HealthCheckRequest request;
    ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
        *dispatcher_, cluster_data.host_fake_connection_));
    ASSERT_TRUE(cluster_data.host_fake_connection_->waitForNewStream(*dispatcher_,
                                                                     cluster_data.host_stream_));
    ASSERT_TRUE(cluster_data.host_stream_->waitForGrpcMessage(*dispatcher_, request));
    ASSERT_TRUE(cluster_data.host_stream_->waitForEndStream(*dispatcher_));

    EXPECT_EQ(cluster_data.host_stream_->headers().getPathValue(), "/grpc.health.v1.Health/Check");
    EXPECT_EQ(cluster_data.host_stream_->headers().getContentTypeValue(),
              Http::Headers::get().ContentTypeValues.Grpc);
    EXPECT_EQ(cluster_data.host_stream_->headers().getHostValue(), cluster_data.name_);
  }

  // Send a gRPC message with the given headers and health check response message.
  void sendGrpcResponse(uint32_t cluster_idx,
                        const Http::TestResponseHeaderMapImpl& response_headers,
                        const grpc::health::v1::HealthCheckResponse& health_check_response) {
    clusters_[cluster_idx].host_stream_->startGrpcStream(false);
    clusters_[cluster_idx].host_stream_->encodeHeaders(response_headers, false);
    clusters_[cluster_idx].host_stream_->sendGrpcMessage(health_check_response);
    clusters_[cluster_idx].host_stream_->finishGrpcStream(Grpc::Status::WellKnownGrpcStatus::Ok);
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, GrpcHealthCheckIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Tests that a healthy endpoint returns a valid gRPC health check response.
TEST_P(GrpcHealthCheckIntegrationTest, SingleEndpointServingGrpc) {
  initialize();

  const uint32_t cluster_idx = 0;
  initGrpcHealthCheck(cluster_idx);

  // Endpoint responds to the health check
  grpc::health::v1::HealthCheckResponse response;
  response.set_status(grpc::health::v1::HealthCheckResponse::SERVING);
  // Send a grpc response.
  sendGrpcResponse(
      cluster_idx,
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", Http::Headers::get().ContentTypeValues.Grpc}},
      response);

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that an unhealthy endpoint returns a valid gRPC health check response.
TEST_P(GrpcHealthCheckIntegrationTest, SingleEndpointNotServingGrpc) {
  initialize();

  const uint32_t cluster_idx = 0;
  initGrpcHealthCheck(cluster_idx);

  // Endpoint responds to the health check
  grpc::health::v1::HealthCheckResponse response;
  response.set_status(grpc::health::v1::HealthCheckResponse::NOT_SERVING);
  // Send a grpc response.
  sendGrpcResponse(
      cluster_idx,
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", Http::Headers::get().ContentTypeValues.Grpc}},
      response);

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that no gRPC health check response results in timeout and unhealthy endpoint.
TEST_P(GrpcHealthCheckIntegrationTest, SingleEndpointTimeoutGrpc) {
  initialize();

  const uint32_t cluster_idx = 0;
  initGrpcHealthCheck(cluster_idx);

  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that a gRPC health check response that returns SERVICE_UNKNOWN is
// properly handled (see https://github.com/envoyproxy/envoy/issues/10825).
TEST_P(GrpcHealthCheckIntegrationTest, SingleEndpointServiceUnknownGrpc) {
  initialize();

  const uint32_t cluster_idx = 0;
  initGrpcHealthCheck(cluster_idx);

  // Endpoint responds to the health check
  grpc::health::v1::HealthCheckResponse response;
  response.set_status(grpc::health::v1::HealthCheckResponse::SERVICE_UNKNOWN);
  // Send a grpc response.
  sendGrpcResponse(
      cluster_idx,
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", Http::Headers::get().ContentTypeValues.Grpc}},
      response);

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that a gRPC health check response that returns an unknown status
// response is properly handled.
TEST_P(GrpcHealthCheckIntegrationTest, SingleEndpointUnknownStatusGrpc) {
  initialize();

  const uint32_t cluster_idx = 0;
  initGrpcHealthCheck(cluster_idx);

  // Endpoint responds to the health check
  grpc::health::v1::HealthCheckResponse response;
  response.set_status(static_cast<grpc::health::v1::HealthCheckResponse::ServingStatus>(123));
  // Send a grpc response.
  sendGrpcResponse(
      cluster_idx,
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", Http::Headers::get().ContentTypeValues.Grpc}},
      response);

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

class ExternalHealthCheckIntegrationTest
    : public Event::TestUsingSimulatedTime,
      public testing::TestWithParam<Network::Address::IpVersion>,
      public HealthCheckIntegrationTestBase {
public:
  ExternalHealthCheckIntegrationTest() : HealthCheckIntegrationTestBase(GetParam()) {}

  void TearDown() override {
    cleanupHostConnections();
    cleanUpXdsConnection();
  }

  // Adds a EXTERNAL active health check specifier to the given cluster, and waits for the first
  // health check probe to be received.
  void initExternalHealthCheck(uint32_t cluster_idx) {
    auto& cluster_data = clusters_[cluster_idx];
    auto& cluster = cluster_data.cluster_;
    auto health_check = addHealthCheck(cluster_data.cluster_);
    auto* socket_address = cluster.mutable_load_assignment()
                               ->mutable_endpoints(0)
                               ->mutable_lb_endpoints(0)
                               ->mutable_endpoint()
                               ->mutable_health_check_config()
                               ->mutable_address()
                               ->mutable_socket_address();

    health_check->mutable_tcp_health_check()->mutable_send()->set_text("50696E67"); // "Ping"
    health_check->mutable_tcp_health_check()->add_receive()->set_text("506F6E67");  // "Pong"

    socket_address->set_address(Network::Test::getLoopbackAddressString(ip_version_));
    socket_address->set_port_value(
        cluster_data.external_host_upstream_->localAddress()->ip()->port());

    // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");

    // Wait for upstream to receive EXTERNAL HC request.
    ASSERT_TRUE(cluster_data.external_host_upstream_->waitForRawConnection(
        cluster_data.external_host_fake_raw_connection_));
    ASSERT_TRUE(cluster_data.external_host_fake_raw_connection_->waitForData(
        FakeRawConnection::waitForInexactMatch("Ping")));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ExternalHealthCheckIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Tests that a healthy endpoint returns a valid EXTERNAL health check response.
TEST_P(ExternalHealthCheckIntegrationTest, SingleEndpointHealthyExternal) {
  const uint32_t cluster_idx = 0;
  initialize();
  initExternalHealthCheck(cluster_idx);

  AssertionResult result = clusters_[cluster_idx].external_host_fake_raw_connection_->write("Pong");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that an invalid response fails the health check.
TEST_P(ExternalHealthCheckIntegrationTest, SingleEndpointWrongResponseExternal) {
  const uint32_t cluster_idx = 0;
  initialize();
  initExternalHealthCheck(cluster_idx);

  // Send the wrong reply ("Pong" is expected).
  AssertionResult result =
      clusters_[cluster_idx].external_host_fake_raw_connection_->write("Poong");
  RELEASE_ASSERT(result, result.message());

  // Envoy will wait until timeout occurs because no correct reply was received.
  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Tests that no EXTERNAL health check response results in timeout and unhealthy endpoint.
TEST_P(ExternalHealthCheckIntegrationTest, SingleEndpointTimeoutExternal) {
  const uint32_t cluster_idx = 0;
  initialize();
  initExternalHealthCheck(cluster_idx);

  // Increase time until timeout (30s).
  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Test HTTP health check with POST method and payload
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointHealthyHttpWithPayload) {
  const uint32_t cluster_idx = 0;
  initialize();

  // Setup HTTP health check with POST method and payload
  const envoy::type::v3::CodecClientType codec_client_type =
      (Http::CodecType::HTTP1 == upstream_protocol_) ? envoy::type::v3::CodecClientType::HTTP1
                                                     : envoy::type::v3::CodecClientType::HTTP2;

  auto& cluster_data = clusters_[cluster_idx];
  auto* health_check = addHealthCheck(cluster_data.cluster_);
  health_check->mutable_http_health_check()->set_path("/api/health");
  health_check->mutable_http_health_check()->set_method(envoy::config::core::v3::POST);
  health_check->mutable_http_health_check()->set_codec_client_type(codec_client_type);

  // Set request payload
  health_check->mutable_http_health_check()->mutable_send()->set_text(
      "48656C6C6F20576F726C64"); // "Hello World" in hex

  health_check->mutable_unhealthy_threshold()->set_value(1);

  // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                             {cluster_data.cluster_},
                                                             {cluster_data.cluster_}, {}, "55");

  // Wait for upstream to receive health check request.
  ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
      *dispatcher_, cluster_data.host_fake_connection_));
  ASSERT_TRUE(cluster_data.host_fake_connection_->waitForNewStream(*dispatcher_,
                                                                   cluster_data.host_stream_));
  ASSERT_TRUE(cluster_data.host_stream_->waitForEndStream(*dispatcher_));

  // Verify the health check request
  EXPECT_EQ(cluster_data.host_stream_->headers().getPathValue(), "/api/health");
  EXPECT_EQ(cluster_data.host_stream_->headers().getMethodValue(), "POST");
  EXPECT_EQ(cluster_data.host_stream_->headers().getHostValue(), cluster_data.name_);
  EXPECT_EQ(cluster_data.host_stream_->headers().getContentLengthValue(),
            "11"); // "Hello World" is 11 bytes

  // Verify the request body
  EXPECT_EQ(cluster_data.host_stream_->body().toString(), "Hello World");

  // Endpoint responds with healthy status to the health check.
  cluster_data.host_stream_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}},
                                           false);
  cluster_data.host_stream_->encodeData(1024, true);

  // Verify that Envoy detected the health check response.
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Test HTTP health check with PUT method and binary payload
TEST_P(HttpHealthCheckIntegrationTest, SingleEndpointHealthyHttpWithBinaryPayload) {
  const uint32_t cluster_idx = 0;
  initialize();

  const envoy::type::v3::CodecClientType codec_client_type =
      (Http::CodecType::HTTP1 == upstream_protocol_) ? envoy::type::v3::CodecClientType::HTTP1
                                                     : envoy::type::v3::CodecClientType::HTTP2;

  auto& cluster_data = clusters_[cluster_idx];
  auto* health_check = addHealthCheck(cluster_data.cluster_);
  health_check->mutable_http_health_check()->set_path("/health");
  health_check->mutable_http_health_check()->set_method(envoy::config::core::v3::PUT);
  health_check->mutable_http_health_check()->set_codec_client_type(codec_client_type);

  // Set hex payload - JSON
  const std::string json_payload = "{\"check\":\"health\"}";
  health_check->mutable_http_health_check()->mutable_send()->set_text(
      "7B22636865636B223A226865616C7468227D"); // {"check":"health"} in hex

  health_check->mutable_unhealthy_threshold()->set_value(1);

  // Introduce the cluster using compareDiscoveryRequest / sendDiscoveryResponse.
  EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                             {cluster_data.cluster_},
                                                             {cluster_data.cluster_}, {}, "55");

  // Wait for upstream to receive health check request.
  ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
      *dispatcher_, cluster_data.host_fake_connection_));
  ASSERT_TRUE(cluster_data.host_fake_connection_->waitForNewStream(*dispatcher_,
                                                                   cluster_data.host_stream_));
  ASSERT_TRUE(cluster_data.host_stream_->waitForEndStream(*dispatcher_));

  // Verify the health check request
  EXPECT_EQ(cluster_data.host_stream_->headers().getPathValue(), "/health");
  EXPECT_EQ(cluster_data.host_stream_->headers().getMethodValue(), "PUT");
  EXPECT_EQ(cluster_data.host_stream_->headers().getContentLengthValue(),
            std::to_string(json_payload.length()));

  // Verify the request body
  EXPECT_EQ(cluster_data.host_stream_->body().toString(), json_payload);

  // Endpoint responds with healthy status to the health check.
  cluster_data.host_stream_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}},
                                           false);
  cluster_data.host_stream_->encodeData(1024, true);

  // Verify that Envoy detected the health check response.
  test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
}

// Health checking over TLS with `use_alpn_protocol`, where the codec is selected from
// the protocol negotiated by ALPN, and with a pinned codec, where it is not.
class HttpHealthCheckAlpnIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HealthCheckIntegrationTestBase {
public:
  HttpHealthCheckAlpnIntegrationTest() : HealthCheckIntegrationTestBase(GetParam()) {}

  void TearDown() override {
    cleanupHostConnections();
    cleanUpXdsConnection();
  }

  // Brings up a TLS host upstream that speaks `upstream_protocol` and offers the matching ALPN
  // identifier. `cluster_alpn_protocols` is the static list on the cluster's TLS context and
  // `health_check_alpn_protocols` the health check's `tls_options` override; either may be empty.
  // What the health check connection advertises follows from those two exactly as it does today,
  // since this change adds nothing of its own.
  void initTlsHealthCheck(Http::CodecType upstream_protocol,
                          const std::vector<std::string>& cluster_alpn_protocols,
                          const std::vector<std::string>& health_check_alpn_protocols,
                          bool use_alpn_protocol, uint32_t timeout_seconds = 30,
                          envoy::type::v3::CodecClientType codec_client_type =
                              envoy::type::v3::CodecClientType::HTTP1) {
    host_upstream_tls_ = true;
    upstream_protocol_ = upstream_protocol;
    initialize();

    auto& cluster_data = clusters_[0];
    addUpstreamTls(cluster_data.cluster_, cluster_alpn_protocols);
    auto* health_check = addHealthCheck(cluster_data.cluster_);
    health_check->mutable_timeout()->set_seconds(timeout_seconds);
    health_check->mutable_http_health_check()->set_path("/healthcheck");
    health_check->mutable_http_health_check()->set_use_alpn_protocol(use_alpn_protocol);
    health_check->mutable_http_health_check()->set_codec_client_type(codec_client_type);
    for (const auto& alpn : health_check_alpn_protocols) {
      health_check->mutable_tls_options()->add_alpn_protocols(alpn);
    }

    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster,
                                                               {cluster_data.cluster_},
                                                               {cluster_data.cluster_}, {}, "55");
  }

  // Waits for a health check probe on the host upstream and answers it with a 200. The upstream
  // only produces a stream if Envoy spoke the protocol the upstream negotiated, which is what
  // makes these tests discriminating.
  void expectHealthCheckProbeAndRespond() {
    auto& cluster_data = clusters_[0];
    ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
        *dispatcher_, cluster_data.host_fake_connection_));
    ASSERT_TRUE(cluster_data.host_fake_connection_->waitForNewStream(*dispatcher_,
                                                                     cluster_data.host_stream_));
    ASSERT_TRUE(cluster_data.host_stream_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(cluster_data.host_stream_->headers().getPathValue(), "/healthcheck");

    cluster_data.host_stream_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}},
                                             true);
    test_server_->waitForCounter("cluster.cluster_1.health_check.success", Ge(1));
    EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.failure")->value());
  }

  // Waits for a health check connection, verifies that the TLS handshake completed but no probe
  // is ever decoded on it - which is only the case when Envoy spoke a protocol the upstream does
  // not - and that the check is reported as failing. A probe that was decoded but never answered
  // would also time out into a failure, and so would a failed handshake, so checking the counters
  // alone would not tell those apart from the wrong protocol being spoken.
  void expectHealthCheckFailureWithoutProbe() {
    auto& cluster_data = clusters_[0];
    ASSERT_TRUE(cluster_data.host_upstream_->waitForHttpConnection(
        *dispatcher_, cluster_data.host_fake_connection_));
    test_server_->waitForCounter("cluster.cluster_1.ssl.handshake", Ge(1));
    FakeStreamPtr stream;
    EXPECT_FALSE(cluster_data.host_fake_connection_->waitForNewStream(
        *dispatcher_, stream, std::chrono::milliseconds(500)));
    test_server_->waitForCounter("cluster.cluster_1.health_check.failure", Ge(1));
    EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.health_check.success")->value());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, HttpHealthCheckAlpnIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The handshake settles on h2, so the health check is sent over HTTP/2. With a pinned HTTP/1.1
// codec Envoy would send HTTP/1.1 here and the HTTP/2 upstream would never produce a stream.
TEST_P(HttpHealthCheckAlpnIntegrationTest, NegotiatesHttp2) {
  initTlsHealthCheck(Http::CodecType::HTTP2, {"h2", "http/1.1"}, {},
                     /*use_alpn_protocol=*/true);
  expectHealthCheckProbeAndRespond();
}

// The mirror image: the handshake settles on http/1.1, so the health check is sent over HTTP/1.1.
TEST_P(HttpHealthCheckAlpnIntegrationTest, NegotiatesHttp1) {
  initTlsHealthCheck(Http::CodecType::HTTP1, {"h2", "http/1.1"}, {},
                     /*use_alpn_protocol=*/true);
  expectHealthCheckProbeAndRespond();
}

// `tls_options.alpn_protocols` overrides the cluster's list, so the health check offers only
// http/1.1 and negotiates it, and the probe follows. This is the setup from the issue, an HTTP/2
// cluster whose health check endpoint only speaks HTTP/1.1, which `use_alpn_protocol`
// handles without pinning the health check to a codec.
TEST_P(HttpHealthCheckAlpnIntegrationTest, TlsOptionsAlpnOverridesClusterAlpn) {
  initTlsHealthCheck(Http::CodecType::HTTP1, {"h2"}, {"http/1.1"},
                     /*use_alpn_protocol=*/true);
  expectHealthCheckProbeAndRespond();
}

// With no ALPN configured anywhere the health check advertises nothing, nothing is negotiated, and
// the codec falls back to HTTP/1.1: Envoy speaks HTTP/1.1 to the HTTP/2 upstream, which never
// decodes a probe, and the check fails. Were any ALPN added to the connection, h2 would be
// negotiated and a probe would arrive, so this pins that the option adds none of its own.
TEST_P(HttpHealthCheckAlpnIntegrationTest, WithoutAlpnFallsBackToHttp1) {
  initTlsHealthCheck(Http::CodecType::HTTP2, {}, {}, /*use_alpn_protocol=*/true,
                     /*timeout_seconds=*/1);
  expectHealthCheckFailureWithoutProbe();
}

// The same setup with `codec_client_type: HTTP2` as the fallback: nothing is negotiated, so the
// probe is sent over HTTP/2 and the HTTP/2 upstream answers it.
TEST_P(HttpHealthCheckAlpnIntegrationTest, WithoutAlpnFallsBackToCodecClientType) {
  initTlsHealthCheck(Http::CodecType::HTTP2, {}, {}, /*use_alpn_protocol=*/true,
                     /*timeout_seconds=*/30, envoy::type::v3::CodecClientType::HTTP2);
  expectHealthCheckProbeAndRespond();
}

// A pinned codec ignores the negotiated protocol: Envoy speaks HTTP/1.1 to an upstream that
// negotiated h2, which never decodes a probe, and the health check fails. This is the same outcome
// the cluster's HTTP/1.1 data traffic would get on that host.
TEST_P(HttpHealthCheckAlpnIntegrationTest, PinnedHttp1IgnoresNegotiatedH2) {
  initTlsHealthCheck(Http::CodecType::HTTP2, {"h2", "http/1.1"}, {},
                     /*use_alpn_protocol=*/false, /*timeout_seconds=*/1);
  expectHealthCheckFailureWithoutProbe();
}

} // namespace

class MultiHealthCheckIntegrationTest : public Event::TestUsingSimulatedTime,
                                        public testing::TestWithParam<Network::Address::IpVersion>,
                                        public HttpIntegrationTest {
public:
  MultiHealthCheckIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam(), ConfigHelper::httpProxyConfig()) {}

  void TearDown() override {
    for (auto& conn : hc_connections_) {
      if (conn != nullptr) {
        AssertionResult result = conn->close();
        RELEASE_ASSERT(result, result.message());
      }
    }
  }

  void addMultiTcpHealthChecks(envoy::config::cluster::v3::Cluster* cluster,
                               const std::string& name1, const std::string& name2) {
    addTcpHealthCheck(cluster, name1, 1);
    addTcpHealthCheck(cluster, name2, 2);
  }

  void addTcpHealthCheck(envoy::config::cluster::v3::Cluster* cluster, const std::string& name,
                         int index) {
    auto* hc = cluster->add_health_checks();
    hc->set_name(name);
    hc->mutable_timeout()->set_seconds(30);
    hc->mutable_interval()->CopyFrom(Protobuf::util::TimeUtil::MillisecondsToDuration(100));
    hc->mutable_no_traffic_interval()->CopyFrom(
        Protobuf::util::TimeUtil::MillisecondsToDuration(100));
    hc->mutable_unhealthy_threshold()->set_value(1);
    hc->mutable_healthy_threshold()->set_value(1);
    auto send = fmt::format("Ping{}", index);
    hc->mutable_tcp_health_check()->mutable_send()->set_text(Hex::encode(
        absl::Span<const uint8_t>(reinterpret_cast<const uint8_t*>(send.data()), send.size())));
    auto recv = fmt::format("Pong{}", index);
    hc->mutable_tcp_health_check()->add_receive()->set_text(Hex::encode(
        absl::Span<const uint8_t>(reinterpret_cast<const uint8_t*>(recv.data()), recv.size())));
  }

  void initializeWithStaticCluster(const std::string& name1 = "first",
                                   const std::string& name2 = "second") {
    use_lds_ = false;
    defer_listener_finalization_ = true;

    auto up_config = upstreamConfig();
    up_config.upstream_protocol_ = Http::CodecType::HTTP1;
    host_upstream_ = std::make_unique<FakeUpstream>(0, version_, up_config);

    config_helper_.addConfigModifier(
        [this, name1, name2](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
          cluster->set_name("cluster_1");
          cluster->mutable_connect_timeout()->set_seconds(5);

          auto* load_assignment = cluster->mutable_load_assignment();
          load_assignment->set_cluster_name("cluster_1");
          auto* ep = load_assignment->add_endpoints()->add_lb_endpoints()->mutable_endpoint();
          ep->mutable_address()->mutable_socket_address()->set_address(
              Network::Test::getLoopbackAddressString(GetParam()));
          ep->mutable_address()->mutable_socket_address()->set_port_value(
              host_upstream_->localAddress()->ip()->port());

          addMultiTcpHealthChecks(cluster, name1, name2);
        });

    HttpIntegrationTest::initialize();

    ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
    ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
    ASSERT_TRUE(hc_connections_[0]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
    ASSERT_TRUE(hc_connections_[1]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
  }

  void initializeWithEds() {
    use_lds_ = false;
    defer_listener_finalization_ = true;

    auto up_config = upstreamConfig();
    up_config.upstream_protocol_ = Http::CodecType::HTTP1;
    host_upstream_ = std::make_unique<FakeUpstream>(0, version_, up_config);

    auto cla = ConfigHelper::buildClusterLoadAssignment(
        "cluster_1", Network::Test::getLoopbackAddressString(GetParam()),
        host_upstream_->localAddress()->ip()->port());
    eds_helper_.setEds({cla});

    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
      cluster->set_name("cluster_1");
      cluster->set_type(envoy::config::cluster::v3::Cluster::EDS);
      cluster->mutable_connect_timeout()->set_seconds(5);
      cluster->mutable_eds_cluster_config()
          ->mutable_eds_config()
          ->mutable_path_config_source()
          ->set_path(eds_helper_.edsPath());

      addMultiTcpHealthChecks(cluster, "first", "second");
    });

    HttpIntegrationTest::initialize();

    ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
    ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
    ASSERT_TRUE(hc_connections_[0]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
    ASSERT_TRUE(hc_connections_[1]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
  }

  EdsHelper eds_helper_;
  FakeUpstreamPtr host_upstream_;
  FakeUpstreamPtr host_upstream_2_;
  std::vector<FakeRawConnectionPtr> hc_connections_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, MultiHealthCheckIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(MultiHealthCheckIntegrationTest, BothSubCheckersPass) {
  initializeWithStaticCluster();

  // Write both "Pong1" and "Pong2" to each connection. We don't know which connection maps to
  // which checker, but TCP PayloadMatcher searches for expected bytes anywhere in accumulated
  // data, so the combined payload satisfies either checker.
  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[1]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.membership_total", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.health_check.healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.health_check.degraded", Eq(0));
}

TEST_P(MultiHealthCheckIntegrationTest, OneSubCheckerTimeout) {
  initializeWithStaticCluster();

  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  timeSystem().advanceTimeWait(std::chrono::seconds(30));

  test_server_->waitForCounter("cluster.cluster_1.health_check.name.second.failure", Ge(1));
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(0));
}

TEST_P(MultiHealthCheckIntegrationTest, StatsWithName) {
  initializeWithStaticCluster("first", "second");

  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[1]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));

  test_server_->waitForCounter("cluster.cluster_1.health_check.name.first.attempt", Ge(1));
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.second.attempt", Ge(1));
  test_server_->waitForGauge("cluster.cluster_1.health_check.healthy", Eq(1));
}

TEST_P(MultiHealthCheckIntegrationTest, HostAddAfterStart) {
  initializeWithEds();

  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[1]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));

  auto config = upstreamConfig();
  config.upstream_protocol_ = Http::CodecType::HTTP1;
  host_upstream_2_ = std::make_unique<FakeUpstream>(0, version_, config);

  auto cla = ConfigHelper::buildClusterLoadAssignment(
      "cluster_1", Network::Test::getLoopbackAddressString(GetParam()),
      host_upstream_->localAddress()->ip()->port());
  auto* ep2 = cla.mutable_endpoints(0)->add_lb_endpoints()->mutable_endpoint();
  ep2->mutable_address()->mutable_socket_address()->set_address(
      Network::Test::getLoopbackAddressString(GetParam()));
  ep2->mutable_address()->mutable_socket_address()->set_port_value(
      host_upstream_2_->localAddress()->ip()->port());
  eds_helper_.setEds({cla});

  ASSERT_TRUE(host_upstream_2_->waitForRawConnection(hc_connections_.emplace_back()));
  ASSERT_TRUE(host_upstream_2_->waitForRawConnection(hc_connections_.emplace_back()));
  ASSERT_TRUE(hc_connections_[2]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
  ASSERT_TRUE(hc_connections_[3]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));

  result = hc_connections_[2]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[3]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(2));
  test_server_->waitForGauge("cluster.cluster_1.membership_total", Eq(2));
}

TEST_P(MultiHealthCheckIntegrationTest, HostRemoveAfterStart) {
  initializeWithEds();

  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[1]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));

  envoy::config::endpoint::v3::ClusterLoadAssignment empty_cla;
  empty_cla.set_cluster_name("cluster_1");
  eds_helper_.setEds({empty_cla});

  // The host is kept until it fails a health check. The initial load is the first success.
  test_server_->waitForCounter("cluster.cluster_1.update_success", Ge(2));
  EXPECT_EQ(1, test_server_->gauge("cluster.cluster_1.membership_total")->value());

  // Close a connection so that happens now, rather than when the health check times out.
  result = hc_connections_[0]->close();
  RELEASE_ASSERT(result, result.message());
  hc_connections_[0].reset();

  test_server_->waitForGauge("cluster.cluster_1.membership_total", Eq(0));
}

TEST_P(MultiHealthCheckIntegrationTest, MaxCheckersHealthyThenUnhealthy) {
  constexpr int kNumCheckers = Upstream::MultiHealthChecker::kMaxHealthChecks;

  use_lds_ = false;
  defer_listener_finalization_ = true;

  auto up_config = upstreamConfig();
  up_config.upstream_protocol_ = Http::CodecType::HTTP1;
  host_upstream_ = std::make_unique<FakeUpstream>(0, version_, up_config);

  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->set_name("cluster_1");
    cluster->mutable_connect_timeout()->set_seconds(5);

    auto* load_assignment = cluster->mutable_load_assignment();
    load_assignment->set_cluster_name("cluster_1");
    auto* ep = load_assignment->add_endpoints()->add_lb_endpoints()->mutable_endpoint();
    ep->mutable_address()->mutable_socket_address()->set_address(
        Network::Test::getLoopbackAddressString(GetParam()));
    ep->mutable_address()->mutable_socket_address()->set_port_value(
        host_upstream_->localAddress()->ip()->port());

    for (int i = 0; i < kNumCheckers; i++) {
      addTcpHealthCheck(cluster, absl::StrCat("checker_", i), i);
    }
  });

  HttpIntegrationTest::initialize();

  // Wait for all 32 connections and their initial send data.
  for (int i = 0; i < kNumCheckers; i++) {
    ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
  }
  for (int i = 0; i < kNumCheckers; i++) {
    ASSERT_TRUE(hc_connections_[i]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
  }

  // All checkers respond successfully.
  for (int i = 0; i < kNumCheckers; i++) {
    AssertionResult result = hc_connections_[i]->write(fmt::format("Pong{}", i));
    RELEASE_ASSERT(result, result.message());
  }

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.health_check.healthy", Eq(1));

  // Now let the last checker time out to transition to unhealthy.
  // Close its connection so the next health check attempt fails.
  AssertionResult close_result = hc_connections_[kNumCheckers - 1]->close();
  RELEASE_ASSERT(close_result, close_result.message());
  hc_connections_[kNumCheckers - 1].reset();

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(0));
}

// Verify that x-envoy-immediate-health-check-fail in a proxied upstream response correctly
// propagates EXCLUDED_VIA_IMMEDIATE_HC_FAIL to the real host when using multi health checkers.
// This exercises the cross-thread path: the router sets the flag on a worker thread, which posts
// to the main thread where the multi-checker's flag callbacks run.
TEST_P(MultiHealthCheckIntegrationTest, ImmediateHealthCheckFailCrossThread) {
  use_lds_ = false;
  defer_listener_finalization_ = true;

  auto up_config = upstreamConfig();
  up_config.upstream_protocol_ = Http::CodecType::HTTP1;
  host_upstream_ = std::make_unique<FakeUpstream>(0, version_, up_config);

  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->set_name("cluster_1");
    cluster->mutable_connect_timeout()->set_seconds(5);

    auto* load_assignment = cluster->mutable_load_assignment();
    load_assignment->set_cluster_name("cluster_1");
    auto* ep = load_assignment->add_endpoints()->add_lb_endpoints()->mutable_endpoint();
    ep->mutable_address()->mutable_socket_address()->set_address(
        Network::Test::getLoopbackAddressString(GetParam()));
    ep->mutable_address()->mutable_socket_address()->set_port_value(
        host_upstream_->localAddress()->ip()->port());

    addMultiTcpHealthChecks(cluster, "first", "second");
  });

  // Route traffic to cluster_1 so proxied requests reach the multi-HC host.
  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    hcm.mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_routes(0)
        ->mutable_route()
        ->set_cluster("cluster_1");
  });

  HttpIntegrationTest::initialize();

  // Wait for both TCP health check connections.
  ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
  ASSERT_TRUE(host_upstream_->waitForRawConnection(hc_connections_.emplace_back()));
  ASSERT_TRUE(hc_connections_[0]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));
  ASSERT_TRUE(hc_connections_[1]->waitForData(FakeRawConnection::waitForInexactMatch("Ping")));

  // Make both health checks pass.
  AssertionResult result = hc_connections_[0]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());
  result = hc_connections_[1]->write("Pong1Pong2");
  RELEASE_ASSERT(result, result.message());

  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_excluded")->value());

  // Register listener ports now that health checks have passed and the listener is ready.
  registerTestServerPorts({"http"});

  // Send a request through the proxy to cluster_1.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}});

  // Wait for the request to arrive at the upstream.
  FakeHttpConnectionPtr upstream_conn;
  ASSERT_TRUE(host_upstream_->waitForHttpConnection(*dispatcher_, upstream_conn));
  FakeStreamPtr upstream_request;
  ASSERT_TRUE(upstream_conn->waitForNewStream(*dispatcher_, upstream_request));
  ASSERT_TRUE(upstream_request->waitForEndStream(*dispatcher_));

  // Upstream responds with x-envoy-immediate-health-check-fail header.
  // This triggers setUnhealthyCrossThread from the worker thread.
  upstream_request->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"},
                                      {"x-envoy-immediate-health-check-fail", "true"}},
      true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // The EXCLUDED_VIA_IMMEDIATE_HC_FAIL flag should propagate to the real host
  // via the multi-checker's aggregation, visible as membership_excluded.
  test_server_->waitForGauge("cluster.cluster_1.membership_excluded", Eq(1));

  codec_client_->close();
  result = upstream_conn->close();
  RELEASE_ASSERT(result, result.message());
}

// Verify that x-envoy-immediate-health-check-fail in the response to an HTTP health check excludes
// the host when using multi health checkers, and that the host is included again once it passes.
TEST_P(MultiHealthCheckIntegrationTest, ImmediateHealthCheckFailHttpHealthCheck) {
  use_lds_ = false;
  defer_listener_finalization_ = true;

  auto up_config = upstreamConfig();
  up_config.upstream_protocol_ = Http::CodecType::HTTP1;
  host_upstream_ = std::make_unique<FakeUpstream>(0, version_, up_config);

  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->set_name("cluster_1");
    cluster->mutable_connect_timeout()->set_seconds(5);

    auto* load_assignment = cluster->mutable_load_assignment();
    load_assignment->set_cluster_name("cluster_1");
    auto* ep = load_assignment->add_endpoints()->add_lb_endpoints()->mutable_endpoint();
    ep->mutable_address()->mutable_socket_address()->set_address(
        Network::Test::getLoopbackAddressString(GetParam()));
    ep->mutable_address()->mutable_socket_address()->set_port_value(
        host_upstream_->localAddress()->ip()->port());

    // Each health check uses its own path, so the upstream can tell them apart.
    for (const char* name : {"first", "second"}) {
      auto* hc = cluster->add_health_checks();
      hc->set_name(name);
      hc->mutable_timeout()->set_seconds(30);
      hc->mutable_interval()->set_seconds(1);
      hc->mutable_no_traffic_interval()->set_seconds(1);
      hc->mutable_unhealthy_threshold()->set_value(1);
      hc->mutable_healthy_threshold()->set_value(1);
      hc->mutable_http_health_check()->set_path(absl::StrCat("/", name));
    }
  });

  HttpIntegrationTest::initialize();

  std::vector<FakeHttpConnectionPtr> hc_connections(2);
  for (auto& connection : hc_connections) {
    ASSERT_TRUE(host_upstream_->waitForHttpConnection(*dispatcher_, connection));
  }
  // Keep streams alive until the connections are closed, as encodeHeaders() posts work that
  // references the FakeStream on the upstream thread.
  std::vector<FakeStreamPtr> hc_streams;

  // Responds to the next check of each health check. The interval timer is armed after the previous
  // result is reported, so time is advanced until the check is sent rather than once.
  auto respond = [&](const Http::TestResponseHeaderMapImpl& first_response,
                     const Http::TestResponseHeaderMapImpl& second_response) {
    for (auto& connection : hc_connections) {
      FakeStreamPtr stream;
      for (int attempt = 0;
           !connection->waitForNewStream(*dispatcher_, stream, std::chrono::milliseconds(200));
           ++attempt) {
        RELEASE_ASSERT(attempt < 20, "Timed out waiting for a health check.");
        timeSystem().advanceTimeWait(std::chrono::seconds(1));
      }
      AssertionResult result = stream->waitForEndStream(*dispatcher_);
      RELEASE_ASSERT(result, result.message());
      stream->encodeHeaders(
          stream->headers().getPathValue() == "/first" ? first_response : second_response, true);
      hc_streams.push_back(std::move(stream));
    }
  };

  const Http::TestResponseHeaderMapImpl pass{{":status", "200"}};
  const Http::TestResponseHeaderMapImpl immediate_fail{
      {":status", "503"}, {"x-envoy-immediate-health-check-fail", "true"}};

  // Both health checks pass.
  respond(pass, pass);
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.first.success", Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.second.success", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_excluded")->value());

  // The second health check fails with the immediate health check fail header.
  respond(pass, immediate_fail);
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.first.success", Eq(2));
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.second.failure", Eq(1));
  test_server_->waitForGauge("cluster.cluster_1.membership_excluded", Eq(1));
  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_1.membership_healthy")->value());

  // Both health checks pass again, and the host is included again.
  respond(pass, pass);
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.first.success", Eq(3));
  test_server_->waitForCounter("cluster.cluster_1.health_check.name.second.success", Eq(2));
  test_server_->waitForGauge("cluster.cluster_1.membership_excluded", Eq(0));
  test_server_->waitForGauge("cluster.cluster_1.membership_healthy", Eq(1));

  for (auto& connection : hc_connections) {
    AssertionResult result = connection->close();
    RELEASE_ASSERT(result, result.message());
    result = connection->waitForDisconnect();
    RELEASE_ASSERT(result, result.message());
  }
}

} // namespace Envoy
