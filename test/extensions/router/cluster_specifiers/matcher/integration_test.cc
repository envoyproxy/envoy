#include <optional>

#include "envoy/extensions/router/cluster_specifiers/matcher/v3/matcher.pb.h"

#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"

#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Router {
namespace Matcher {
namespace {

class IntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                        public HttpIntegrationTest {
public:
  IntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void setupTest(bool refresh_filter = false, const std::string& matcher_yaml = "",
                 std::optional<bool> validate_clusters = std::nullopt,
                 bool autonomous_upstream = true, bool add_secondary_cluster = false) {
    autonomous_upstream_ = autonomous_upstream;
    if (add_secondary_cluster) {
      setUpstreamCount(2);
    }

    if (refresh_filter) {
      config_helper_.prependFilter(R"EOF(
        name: refresh-route-cluster
        typed_config:
          "@type": type.googleapis.com/test.integration.filters.RefreshRouteClusterConfig
      )EOF");
    }

    const std::string config_yaml = matcher_yaml.empty() ? R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: prod
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  on_no_match:
    action:
      name: "non-exist-default-cluster"
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
        cluster: "non-exist-default-cluster"
  )EOF"
                                                         : matcher_yaml;

    config_helper_.addConfigModifier(
        [config_yaml, validate_clusters](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          envoy::extensions::router::cluster_specifiers::matcher::v3::MatcherClusterSpecifier
              config;
          TestUtility::loadFromYaml(config_yaml, config);

          if (validate_clusters.has_value()) {
            hcm.mutable_route_config()->mutable_validate_clusters()->set_value(*validate_clusters);
          }
          hcm.mutable_route_config()
              ->mutable_virtual_hosts(0)
              ->mutable_routes(0)
              ->mutable_route()
              ->clear_cluster();
          std::ignore = hcm.mutable_route_config()
                            ->mutable_virtual_hosts(0)
                            ->mutable_routes(0)
                            ->mutable_route()
                            ->mutable_inline_cluster_specifier_plugin()
                            ->mutable_extension()
                            ->mutable_typed_config()
                            ->PackFrom(config);
          *hcm.mutable_route_config()
               ->mutable_virtual_hosts(0)
               ->mutable_routes(0)
               ->mutable_route()
               ->mutable_inline_cluster_specifier_plugin()
               ->mutable_extension()
               ->mutable_name() = "matcher-based-specifier";
        });
    config_helper_.addConfigModifier([add_secondary_cluster](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_static_resources()->mutable_clusters(0)->mutable_name() = "prod-cluster";
      if (add_secondary_cluster) {
        auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
        cluster->MergeFrom(bootstrap.static_resources().clusters(0));
        cluster->set_name("secondary-cluster");
      }
    });

    HttpIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, IntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(IntegrationTest, HeaderMatcher) {
  // Disable validate_clusters because the default matcher intentionally targets
  // non-exist-default-cluster to exercise missing-cluster handling.
  setupTest(/*refresh_filter=*/false, "", /*validate_clusters=*/false);

  Http::TestRequestHeaderMapImpl hit_non_exist_default_cluster{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "example.com"},
  };
  codec_client_ = makeHttpConnection(lookupPort("http"));
  {
    auto response = codec_client_->makeHeaderOnlyRequest(hit_non_exist_default_cluster);
    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("503", response->headers().Status()->value().getStringView());
  }

  Http::TestRequestHeaderMapImpl hot_prod_cluster{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "example.com"},
      {"env", "prod"},
  };
  {
    auto response = codec_client_->makeHeaderOnlyRequest(hot_prod_cluster);
    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  }
}

TEST_P(IntegrationTest, HeaderMatcherWithRefreshRouteCluster) {
  // Disable validate_clusters because the default matcher intentionally starts on
  // non-exist-default-cluster before refresh-route-cluster switches to prod-cluster.
  setupTest(/*refresh_filter=*/true, "", /*validate_clusters=*/false);

  Http::TestRequestHeaderMapImpl hit_non_exist_default_cluster{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "example.com"},
  };
  codec_client_ = makeHttpConnection(lookupPort("http"));
  {
    // The initial request will hit the non-exist-default-cluster. Then the refresh-route-cluster
    // filter will insert 'env: prod' header to headers and refresh the route cluster and will
    // hit the prod-cluster.
    auto response = codec_client_->makeHeaderOnlyRequest(hit_non_exist_default_cluster);
    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());

    EXPECT_EQ("non-exist-default-cluster", response->headers()
                                               .get(Http::LowerCaseString("initial-cluster"))[0]
                                               ->value()
                                               .getStringView());
    EXPECT_EQ("false", response->headers()
                           .get(Http::LowerCaseString("has-initial-cluster-info"))[0]
                           ->value()
                           .getStringView());

    EXPECT_EQ("prod-cluster", response->headers()
                                  .get(Http::LowerCaseString("refreshed-cluster"))[0]
                                  ->value()
                                  .getStringView());
    EXPECT_EQ("true", response->headers()
                          .get(Http::LowerCaseString("has-refreshed-cluster-info"))[0]
                          ->value()
                          .getStringView());
  }
}

TEST_P(IntegrationTest, RefreshRouteClusterClearsStaleClusterOnNoMatch) {
  const std::string staging_only_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: env
          value_match:
            exact: staging
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  )EOF";

  setupTest(/*refresh_filter=*/true, staging_only_yaml, /*validate_clusters=*/true);

  // Initial request matches staging -> prod-cluster. Then refresh-route-cluster overwrites
  // env=prod and refreshes the cluster. With no matching branch and no on_no_match, the stale
  // prod-cluster must be cleared rather than reused.
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "example.com"},
      {"env", "staging"},
  };
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().Status()->value().getStringView());

  EXPECT_EQ("prod-cluster", response->headers()
                                .get(Http::LowerCaseString("initial-cluster"))[0]
                                ->value()
                                .getStringView());
  EXPECT_EQ("true", response->headers()
                        .get(Http::LowerCaseString("has-initial-cluster-info"))[0]
                        ->value()
                        .getStringView());

  EXPECT_EQ("", response->headers()
                    .get(Http::LowerCaseString("refreshed-cluster"))[0]
                    ->value()
                    .getStringView());
  EXPECT_EQ("false", response->headers()
                         .get(Http::LowerCaseString("has-refreshed-cluster-info"))[0]
                         ->value()
                         .getStringView());
}

TEST_P(IntegrationTest, ValidateClustersRejectsUnknownCluster) {
  use_lds_ = false;
  EXPECT_DEATH(setupTest(/*refresh_filter=*/false, "", /*validate_clusters=*/true),
               "route: unknown cluster 'non-exist-default-cluster'");
}

TEST_P(IntegrationTest, ValidateClustersDefaultRejectsUnknownStaticCluster) {
  use_lds_ = false;
  // Inline static route configs default validate_clusters to true.
  EXPECT_DEATH(setupTest(/*refresh_filter=*/false, "", /*validate_clusters=*/std::nullopt),
               "route: unknown cluster 'non-exist-default-cluster'");
}

TEST_P(IntegrationTest, CrossClusterRetrySwitchesCluster) {
  const std::string retry_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: "header"
            typed_config:
              '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: x-envoy-attempt-count
          value_match:
            exact: "1"
      on_match:
        action:
          name: "secondary-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "secondary-cluster"
  on_no_match:
    action:
      name: "prod-cluster"
      typed_config:
        '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
        cluster: "prod-cluster"
  )EOF";

  useAccessLog("cluster=%UPSTREAM_CLUSTER% attempts=%UPSTREAM_REQUEST_ATTEMPT_COUNT%");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* vh = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        vh->set_include_request_attempt_count(true);
        auto* retry_policy = vh->mutable_routes(0)->mutable_route()->mutable_retry_policy();
        retry_policy->set_retry_on("5xx");
        retry_policy->mutable_num_retries()->set_value(1);
        retry_policy->set_refresh_cluster_on_retry(true);
      });
  setupTest(/*refresh_filter=*/false, retry_yaml, /*validate_clusters=*/std::nullopt,
            /*autonomous_upstream=*/false, /*add_secondary_cluster=*/true);

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "example.com"}};
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // Attempt 1 routes to prod-cluster (upstream 0) and fails with 503.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("1", upstream_request_->headers().getEnvoyAttemptCountValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // Attempt 2 refreshes the matcher (x-envoy-attempt-count == 1 during doRetry) and switches to
  // secondary-cluster (upstream 1).
  FakeHttpConnectionPtr secondary_connection;
  FakeStreamPtr secondary_request;
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, secondary_connection));
  ASSERT_TRUE(secondary_connection->waitForNewStream(*dispatcher_, secondary_request));
  ASSERT_TRUE(secondary_request->waitForEndStream(*dispatcher_));
  EXPECT_EQ("2", secondary_request->headers().getEnvoyAttemptCountValue());
  secondary_request->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("cluster=secondary-cluster attempts=2", waitForAccessLog(access_log_name_));

  ASSERT_TRUE(secondary_connection->close());
  ASSERT_TRUE(secondary_connection->waitForDisconnect());
}

TEST_P(IntegrationTest, CrossClusterRetryNoMatchClearsStaleCluster) {
  const std::string retry_no_match_yaml = R"EOF(
cluster_matcher:
  matcher_list:
    matchers:
    - predicate:
        not_matcher:
          single_predicate:
            input:
              name: "header"
              typed_config:
                '@type': type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: x-envoy-attempt-count
            value_match:
              exact: "1"
      on_match:
        action:
          name: "prod-cluster"
          typed_config:
            '@type': type.googleapis.com/envoy.extensions.router.cluster_specifiers.matcher.v3.ClusterAction
            cluster: "prod-cluster"
  )EOF";

  useAccessLog("cluster=%UPSTREAM_CLUSTER% flags=%RESPONSE_FLAGS% "
               "details=%RESPONSE_CODE_DETAILS% attempts=%UPSTREAM_REQUEST_ATTEMPT_COUNT%");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* vh = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        vh->set_include_request_attempt_count(true);
        auto* retry_policy = vh->mutable_routes(0)->mutable_route()->mutable_retry_policy();
        retry_policy->set_retry_on("5xx");
        retry_policy->mutable_num_retries()->set_value(1);
        retry_policy->set_refresh_cluster_on_retry(true);
      });
  setupTest(/*refresh_filter=*/false, retry_no_match_yaml, /*validate_clusters=*/std::nullopt,
            /*autonomous_upstream=*/false);

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "example.com"}};
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // Attempt 1 routes to prod-cluster and fails with 503. On retry, refreshRouteCluster() finds no
  // match and clears the stale cluster so no second upstream request is sent.
  waitForNextUpstreamRequest();
  EXPECT_EQ("1", upstream_request_->headers().getEnvoyAttemptCountValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().Status()->value().getStringView());
  EXPECT_EQ("cluster=- flags=UH details=no_healthy_upstream attempts=2",
            waitForAccessLog(access_log_name_));
}

} // namespace
} // namespace Matcher
} // namespace Router
} // namespace Extensions
} // namespace Envoy
