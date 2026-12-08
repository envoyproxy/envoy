#include <algorithm>
#include <string>
#include <vector>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/filters/http/header_to_metadata/v3/header_to_metadata.pb.h"
#include "envoy/extensions/queue_policy/fair_queue/v3/fair_queue.pb.h"

#include "test/integration/http_integration.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

constexpr absl::string_view TenantHeader = "x-tenant-id";
constexpr absl::string_view RequestIdHeader = "x-req-id";

// Integration tests exercising end-to-end downstream StreamInfo dynamic metadata plumbing from
// Router::UpstreamRequest through HttpConnPoolImplBase into FairQueue.
class FairQueuePolicyIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                       public HttpIntegrationTest {
public:
  FairQueuePolicyIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam()) {
    setUpstreamProtocol(Http::CodecType::HTTP1);
  }

  // Configures header_to_metadata on the downstream filter chain and fair_queue on cluster_0 with
  // a single upstream connection so concurrent requests enter the pending stream queue.
  void initializeFairQueueProxy() {
    config_helper_.prependFilter(R"EOF(
name: envoy.filters.http.header_to_metadata
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.header_to_metadata.v3.Config
  request_rules:
    - header: x-tenant-id
      on_header_present:
        metadata_namespace: envoy.filters.http.header_to_metadata
        key: tenant_id
        type: STRING
)EOF");

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      auto* thresholds = cluster->mutable_circuit_breakers()->add_thresholds();
      thresholds->mutable_max_connections()->set_value(1);
      thresholds->mutable_max_pending_requests()->set_value(100);

      envoy::extensions::queue_policy::fair_queue::v3::FairQueuePolicyConfig fq_config;
      fq_config.mutable_class_metadata_key()->set_key("envoy.filters.http.header_to_metadata");
      fq_config.mutable_class_metadata_key()->add_path()->set_key("tenant_id");
      fq_config.mutable_num_buckets()->set_value(1024);
      fq_config.mutable_perturbation_interval()->set_seconds(0);

      auto* pending_rq_policy = cluster->mutable_queuing_policies()->mutable_pending_rq_policy();
      pending_rq_policy->set_name("envoy.queue_policy.fair_queue");
      ASSERT_TRUE(pending_rq_policy->mutable_typed_config()->PackFrom(fq_config));
    });

    initialize();
  }

  // Builds GET request headers tagged with tenant and request-ID headers.
  Http::TestRequestHeaderMapImpl makeTenantHeaders(absl::string_view tenant,
                                                   absl::string_view req_id) {
    Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                           {":path", "/test"},
                                           {":scheme", "http"},
                                           {":authority", "host"},
                                           {std::string(RequestIdHeader), std::string(req_id)}};
    if (!tenant.empty()) {
      headers.addCopy(Http::LowerCaseString(std::string(TenantHeader)), std::string(tenant));
    }
    return headers;
  }

  // Waits for the next request on the single upstream connection, captures its x-req-id header,
  // and immediately sends a 200 OK response.
  std::string handleNextUpstreamRequest() {
    FakeStreamPtr stream;
    EXPECT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, stream));
    EXPECT_TRUE(stream->waitForEndStream(*dispatcher_));
    const auto req_id_values =
        stream->headers().get(Http::LowerCaseString(std::string(RequestIdHeader)));
    EXPECT_FALSE(req_id_values.empty());
    const std::string req_id =
        req_id_values.empty() ? "" : std::string(req_id_values[0]->value().getStringView());
    stream->encodeHeaders(default_response_headers_, true);
    return req_id;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, FairQueuePolicyIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(FairQueuePolicyIntegrationTest, FairQueueIsolatesTenantsEndToEnd) {
  initializeFairQueueProxy();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Send a blocker request to occupy the single HTTP/1.1 upstream connection.
  auto blocker_response = codec_client_->makeHeaderOnlyRequest(makeTenantHeaders("blocker", "blk"));
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Queue 4 noisy-neighbor requests followed by 1 well-behaved tenant request.
  std::vector<IntegrationStreamDecoderPtr> responses;
  for (int i = 0; i < 4; ++i) {
    responses.push_back(codec_client_->makeHeaderOnlyRequest(
        makeTenantHeaders("noisy_tenant", absl::StrCat("noisy-", i))));
  }
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(4));

  responses.push_back(
      codec_client_->makeHeaderOnlyRequest(makeTenantHeaders("wb_tenant_0", "good-0")));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(5));

  // Release the blocker so queued streams dispatch one at a time in FairQueue order.
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(blocker_response->waitForEndStream());
  EXPECT_EQ("200", blocker_response->headers().getStatusValue());

  std::vector<std::string> dispatch_order;
  dispatch_order.reserve(5);
  for (int i = 0; i < 5; ++i) {
    dispatch_order.push_back(handleNextUpstreamRequest());
  }

  for (auto& response : responses) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // With ``perturbation_interval=0s`` (seed 0) and ``num_buckets=1024``, the noisy and
  // well-behaved tenants deterministically hash to disjoint buckets, and the noisy tenant occupies
  // at most 2 buckets under power-of-two choices. Therefore good-0 must dispatch strictly ahead of
  // noisy-2 and noisy-3.
  const auto good_it = std::find(dispatch_order.begin(), dispatch_order.end(), "good-0");
  ASSERT_NE(good_it, dispatch_order.end());
  const size_t good_pos = static_cast<size_t>(std::distance(dispatch_order.begin(), good_it));
  EXPECT_LE(good_pos, 2u);
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(0));
  cleanupUpstreamAndDownstream();
}

TEST_P(FairQueuePolicyIntegrationTest, DownstreamResetWhilePendingReleasesStreamSafely) {
  initializeFairQueueProxy();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Occupy the single upstream connection with a blocker request.
  auto blocker_response = codec_client_->makeHeaderOnlyRequest(makeTenantHeaders("blocker", "blk"));
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Enqueue two pending requests, then reset the first downstream stream while it is still queued.
  auto cancelled = codec_client_->startRequest(makeTenantHeaders("cancel_tenant", "cancel-0"));
  auto kept_response =
      codec_client_->makeHeaderOnlyRequest(makeTenantHeaders("keep_tenant", "keep-0"));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(2));

  codec_client_->sendReset(cancelled.first);
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(1));

  // Release the blocker and verify only the surviving queued request reaches upstream.
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(blocker_response->waitForEndStream());
  EXPECT_EQ("200", blocker_response->headers().getStatusValue());

  EXPECT_EQ("keep-0", handleNextUpstreamRequest());
  ASSERT_TRUE(kept_response->waitForEndStream());
  EXPECT_EQ("200", kept_response->headers().getStatusValue());
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", testing::Eq(0));
  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
