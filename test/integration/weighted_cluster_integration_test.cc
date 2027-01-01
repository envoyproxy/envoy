#include <cstdint>
#include <iterator>
#include <numeric>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/filters/http/header_mutation/v3/header_mutation.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "test/integration/filters/repick_cluster_filter.h"
#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

class WeightedClusterIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                       public HttpIntegrationTest {
public:
  WeightedClusterIntegrationTest()
      : HttpIntegrationTest(Http::CodecClient::Type::HTTP2, GetParam()) {}

  void createUpstreams() override {
    setUpstreamProtocol(FakeHttpConnection::Type::HTTP2);
    //  Add two fake upstreams
    for (int i = 0; i < 2; ++i) {
      addFakeUpstream(FakeHttpConnection::Type::HTTP2);
    }
  }

  void initializeConfig(const std::vector<uint64_t>& weights, bool test_header_mutation = false,
                        bool test_path_rewrite = false) {
    // Set the cluster configuration for `cluster_1`
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
      cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      cluster->set_name(std::string(Envoy::RepickClusterFilter::ClusterName));
      ConfigHelper::setHttp2(*cluster);
    });

    // Add the custom filter.
    config_helper_.addFilter(R"EOF(
      name: repick-cluster-filter
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.RepickClusterFilterConfig
    )EOF");
    if (test_header_mutation) {
      config_helper_.addFilter(R"EOF(
        name: envoy.filters.http.header_mutation
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.header_mutation.v3.HeaderMutation
      )EOF");
    }

    // Modify route with weighted cluster configuration.
    config_helper_.addConfigModifier(
        [&weights, &test_header_mutation](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          auto* weighted_clusters = hcm.mutable_route_config()
                                        ->mutable_virtual_hosts(0)
                                        ->mutable_routes(0)
                                        ->mutable_route()
                                        ->mutable_weighted_clusters();

          // Add a cluster with `name` specified.
          auto* cluster = weighted_clusters->add_clusters();
          cluster->set_name("cluster_0");
          cluster->mutable_weight()->set_value(weights[0]);

          if (test_header_mutation) {
            envoy::config::core::v3::HeaderValueOption* header_value_option =
                cluster->mutable_request_headers_to_add()->Add();
            auto* mutable_header = header_value_option->mutable_header();
            mutable_header->set_key("x-cluster-name-test");
            mutable_header->set_value("cluster_0");

            envoy::extensions::filters::http::header_mutation::v3::HeaderMutationPerRoute
                header_mutation;
            std::string header_mutation_config = R"EOF(
              mutations:
                response_mutations:
                - append:
                    header:
                      key: "x-cluster-header-mutation-test"
                      value: "cluster-0"
            )EOF";
            TestUtility::loadFromYaml(header_mutation_config, header_mutation);
            std::ignore =
                (*cluster->mutable_typed_per_filter_config())["envoy.filters.http.header_mutation"]
                    .PackFrom(header_mutation);
          }

          // Add a cluster with `cluster_header` specified.
          cluster = weighted_clusters->add_clusters();
          cluster->set_cluster_header(std::string(Envoy::RepickClusterFilter::ClusterHeaderName));
          cluster->mutable_weight()->set_value(weights[1]);
        });
    if (test_path_rewrite) {
      addPathRewrites();
    }

    HttpIntegrationTest::initialize();
  }

  // Gives each weighted cluster its own path rewrite, on top of a route-level rewrite, and retries
  // on another cluster.
  void addPathRewrites() {
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
          route->mutable_match()->set_prefix("/test");
          auto* action = route->mutable_route();
          action->set_prefix_rewrite("/fallback");
          action->mutable_retry_policy()->set_retry_on("5xx");
          action->mutable_retry_policy()->mutable_num_retries()->set_value(1);
          action->mutable_retry_policy()->set_refresh_cluster_on_retry(true);

          auto* clusters = action->mutable_weighted_clusters()->mutable_clusters();
          clusters->at(0).set_prefix_rewrite("/v0");
          auto* regex_rewrite = clusters->at(1).mutable_regex_rewrite();
          regex_rewrite->mutable_pattern()->set_regex("^/test/(.*)$");
          regex_rewrite->set_substitution("/v1/\\1");
        });
  }

  void expectUpstreamPath(absl::string_view path) {
    EXPECT_EQ(path, upstream_request_->headers().getPathValue());
    EXPECT_EQ("/test/long/url?q=1", upstream_request_->headers().getEnvoyOriginalPathValue());
  }

  const Http::TestRequestHeaderMapImpl path_rewrite_request_headers_{
      {":method", "GET"},
      {":path", "/test/long/url?q=1"},
      {":scheme", "http"},
      {":authority", "host"}};

  const std::vector<uint64_t>& getDefaultWeights() { return default_weights_; }

  void sendRequestAndValidateResponse(const std::vector<uint64_t>& upstream_indices,
                                      bool check_header_mutation = false) {
    // Create a client aimed at Envoy’s default HTTP port.
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

    // Create some request headers.
    Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                   {":path", "/test/long/url"},
                                                   {":scheme", "http"},
                                                   {":authority", "host"}};

    // Send the request headers from the client, wait until they are received
    // upstream. When they are received, send the default response headers from
    // upstream and wait until they are received at by client.
    Result result = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0,
                                                  upstream_indices);

    // Verify the proxied request was received upstream, as expected.
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(0U, upstream_request_->bodyLength());
    if (check_header_mutation) {
      EXPECT_EQ(
          upstream_request_->headers().get(Http::LowerCaseString("x-cluster-name-test")).size(), 1);
      EXPECT_EQ(result.response->headers()
                    .get(Http::LowerCaseString("x-cluster-header-mutation-test"))
                    .size(),
                1);
    }
    // Verify the proxied response was received downstream, as expected.
    EXPECT_TRUE(result.response->complete());
    EXPECT_EQ("200", result.response->headers().getStatusValue());
    EXPECT_EQ(0U, result.response->body().size());

    // Perform the clean-up.
    cleanupUpstreamAndDownstream();

    // Make sure Envoy saw upstream connection close.
    std::string target_name =
        absl::StrFormat("cluster.cluster_%d.upstream_cx_active", result.upstream_index.value());
    test_server_->waitForGauge(target_name, testing::Eq(0));
  }

private:
  std::vector<uint64_t> default_weights_ = {20, 30};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, WeightedClusterIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Steer the traffic (i.e. send the request) to the weighted cluster with `name` specified.
TEST_P(WeightedClusterIntegrationTest, SteerTrafficToOneClusterWithName) {
  setDeterministicValue();
  initializeConfig(getDefaultWeights());

  // The expected destination cluster upstream is index 0 since the selected
  // value is set to 0 indirectly via `setDeterministicValue()` above to set the weight to 0.
  sendRequestAndValidateResponse({0});

  // Check that the expected upstream cluster has incoming request.
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
}

// Test the header mutations in weighted clusters.
TEST_P(WeightedClusterIntegrationTest, SteerTrafficToOneClusterWithHeaderMutation) {
  setDeterministicValue();
  initializeConfig(getDefaultWeights(), true);

  // The expected destination cluster upstream is index 0 since the selected
  // value is set to 0 indirectly via `setDeterministicValue()` above to set the weight to 0.
  sendRequestAndValidateResponse({0}, true);

  // Check that the expected upstream cluster has incoming request.
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
}

// Steer the traffic (i.e. send the request) to the weighted cluster with `cluster_header`
// specified.
TEST_P(WeightedClusterIntegrationTest, SteerTrafficToOneClusterWithHeader) {
  const std::vector<uint64_t>& default_weights = getDefaultWeights();

  // The index of the cluster with `cluster_header` specified is 1.
  int cluster_header_index = 1;
  // Set the deterministic value to the accumulation of the weights of all clusters with
  // `name`, so we can route the traffic to the first cluster with `cluster_header` based on
  // weighted cluster selection algorithm in `RouteEntryImplBase::pickWeightedCluster()`.
  uint64_t deterministric_value =
      std::accumulate(default_weights.begin(), default_weights.begin() + cluster_header_index, 0UL);
  setDeterministicValue(deterministric_value);

  initializeConfig(default_weights);

  sendRequestAndValidateResponse({static_cast<uint64_t>(cluster_header_index)});

  // Check that the expected upstream cluster has incoming request.
  std::string target_name =
      absl::StrFormat("cluster.cluster_%d.upstream_cx_total", cluster_header_index);
  EXPECT_EQ(test_server_->counter(target_name)->value(), 1);
}

// Steer the traffic (i.e. send the request) to the weighted clusters randomly based on weight.
TEST_P(WeightedClusterIntegrationTest, SplitTrafficRandomly) {
  std::vector<uint64_t> weights = {50, 50};
  int upstream_count = weights.size();
  initializeConfig(weights);

  std::vector<uint64_t> upstream_indices(upstream_count);
  std::iota(std::begin(upstream_indices), std::end(upstream_indices), 0);
  int request_num = 20;
  for (int i = 0; i < request_num; ++i) {
    // The expected destination cluster upstream is randomly selected based on
    // weight, so all the upstreams needs to be available for selection.
    sendRequestAndValidateResponse(upstream_indices);
  }

  std::string target_name;
  // Check that all the upstream clusters have been routed to at least once.
  for (int i = 0; i < upstream_count; ++i) {
    target_name = absl::StrFormat("cluster.cluster_%d.upstream_cx_total", i);
    EXPECT_GE(test_server_->counter(target_name)->value(), 1);
  }
}

// The upstream receives the path that is rewritten by the selected cluster.
TEST_P(WeightedClusterIntegrationTest, PathRewriteByPrefix) {
  setDeterministicValue();
  initializeConfig(getDefaultWeights(), false, true);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRequestAndWaitForResponse(path_rewrite_request_headers_, 0, default_response_headers_, 0, 0);
  expectUpstreamPath("/v0/long/url?q=1");
  cleanupUpstreamAndDownstream();
}

TEST_P(WeightedClusterIntegrationTest, PathRewriteByRegex) {
  // The weight of the first cluster is the start of the range of the second one.
  setDeterministicValue(getDefaultWeights()[0]);
  initializeConfig(getDefaultWeights(), false, true);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRequestAndWaitForResponse(path_rewrite_request_headers_, 0, default_response_headers_, 0, 1);
  expectUpstreamPath("/v1/long/url?q=1");
  cleanupUpstreamAndDownstream();
}

// A retry that selects another cluster keeps the path of the initial attempt.
TEST_P(WeightedClusterIntegrationTest, PathRewriteWithRefreshClusterOnRetry) {
  setDeterministicValue();
  initializeConfig(getDefaultWeights(), false, true);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(path_rewrite_request_headers_);

  waitForNextUpstreamRequest(0);
  expectUpstreamPath("/v0/long/url?q=1");
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // The retry goes to the second cluster, over a new upstream connection.
  FakeHttpConnectionPtr retry_connection;
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, retry_connection));
  ASSERT_TRUE(retry_connection->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  expectUpstreamPath("/v0/long/url?q=1");
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_total")->value());

  upstream_request_.reset();
  ASSERT_TRUE(retry_connection->close());
  ASSERT_TRUE(retry_connection->waitForDisconnect());
  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
