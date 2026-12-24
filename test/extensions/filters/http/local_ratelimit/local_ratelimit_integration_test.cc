#include <chrono>

#include "source/common/config/well_known_names.h"
#include "source/extensions/filters/common/local_ratelimit/local_ratelimit_impl.h"
#include "source/extensions/filters/http/common/ratelimit_headers.h"

#include "test/integration/http_protocol_integration.h"
#include "test/integration/tagged_stats_test_util.h"
#include "test/test_common/test_runtime.h"

#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace {

class LocalRateLimitFilterIntegrationTest : public Event::TestUsingSimulatedTime,
                                            public HttpProtocolIntegrationTest {
protected:
  // Whether the stats store derives tags with the explicit-tags logic (the tag-friendly scope API)
  // rather than with the legacy tag-extraction rules. Both modes must produce identical stat names,
  // tag-extracted names and tags for the filter stats asserted below.
  bool explicitTags() const { return version_ == Network::Address::IpVersion::v4; }

  void initialize() override {
    // Exercise both stats modes without doubling the test matrix: the two IP versions run the
    // server in different modes.
    Stats::TestUtil::setExplicitStatsTags(config_helper_, explicitTags());
    HttpProtocolIntegrationTest::initialize();
    Stats::TestUtil::verifyExplicitStatsTags(*test_server_, explicitTags());
  }

  void initializeFilter(const std::string& filter_config) {
    config_helper_.prependFilter(filter_config);
    initialize();
  }

  void initializePerRouteFilter(const std::string& filter_config) {
    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter filter;
    TestUtility::loadFromYaml(filter_config, filter);
    config_helper_.addConfigModifier(
        [filter](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
          (*route->mutable_typed_per_filter_config())[filter.name()] = filter.typed_config();
        });
    // The filter-level config is disabled, so only the route's config applies.
    initializeFilter(R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
)EOF");
  }

  void initializeFilterWithRds(const std::string& filter_config,
                               const std::string& route_config_name,
                               const std::string& initial_route_config) {
    // Set this flag to true to create fake upstream for xds_cluster.
    create_xds_upstream_ = true;
    // Create static XDS cluster.
    createXdsCluster();

    config_helper_.prependFilter(filter_config);

    // Set RDS config source.
    config_helper_.addConfigModifier(
        [route_config_name](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          hcm.mutable_rds()->set_route_config_name(route_config_name);
          hcm.mutable_rds()->mutable_config_source()->set_resource_api_version(
              envoy::config::core::v3::ApiVersion::V3);
          envoy::config::core::v3::ApiConfigSource* rds_api_config_source =
              hcm.mutable_rds()->mutable_config_source()->mutable_api_config_source();
          rds_api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
          rds_api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
          envoy::config::core::v3::GrpcService* grpc_service =
              rds_api_config_source->add_grpc_services();
          grpc_service->mutable_envoy_grpc()->set_cluster_name("xds_cluster");
        });

    on_server_init_function_ = [&]() {
      AssertionResult result =
          fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();

      EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().RouteConfiguration, "",
                                              {route_config_name}, true));
      sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
          Config::TestTypeUrl::get().RouteConfiguration,
          {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
              initial_route_config)},
          "1");
    };
    initialize();
    registerTestServerPorts({"http"});
  }

  void initializeFilterWithLocalCluster(const std::string& filter_config,
                                        const std::string& initial_local_cluster_endpoints) {
    config_helper_.prependFilter(filter_config);

    // Set this flag to true to create fake upstream for xds_cluster.
    create_xds_upstream_ = true;
    // Create static XDS cluster.
    createXdsCluster();

    // Create local cluster.
    createLocalCluster();

    on_server_init_function_ = [&]() {
      AssertionResult result =
          fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();

      EXPECT_TRUE(compareSotwDiscoveryRequest(Config::TestTypeUrl::get().ClusterLoadAssignment, "",
                                              {"local_cluster"}, true));
      sendSotwDiscoveryResponse<envoy::config::endpoint::v3::ClusterLoadAssignment>(
          Config::TestTypeUrl::get().ClusterLoadAssignment,
          {TestUtility::parseYaml<envoy::config::endpoint::v3::ClusterLoadAssignment>(
              initial_local_cluster_endpoints)},
          "1");
    };
    initialize();
  }

  void createXdsCluster() {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* xds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      xds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      xds_cluster->set_name("xds_cluster");
      ConfigHelper::setHttp2(*xds_cluster);
    });
  }

  void createLocalCluster() {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Set local cluster name to "local_cluster".
      bootstrap.mutable_cluster_manager()->set_local_cluster_name("local_cluster");

      // Create local cluster.
      auto* local_cluster = bootstrap.mutable_static_resources()->add_clusters();
      local_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      local_cluster->set_name("local_cluster");
      local_cluster->clear_load_assignment();

      // This should be EDS cluster to load endpoints dynamically.
      local_cluster->set_type(::envoy::config::cluster::v3::Cluster::EDS);
      local_cluster->mutable_eds_cluster_config()->set_service_name("local_cluster");
      local_cluster->mutable_eds_cluster_config()->mutable_eds_config()->set_resource_api_version(
          envoy::config::core::v3::ApiVersion::V3);
      envoy::config::core::v3::ApiConfigSource* eds_api_config_source =
          local_cluster->mutable_eds_cluster_config()
              ->mutable_eds_config()
              ->mutable_api_config_source();
      eds_api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
      eds_api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
      envoy::config::core::v3::GrpcService* grpc_service =
          eds_api_config_source->add_grpc_services();
      grpc_service->mutable_envoy_grpc()->set_cluster_name("xds_cluster");
    });
  }

  void cleanUpXdsConnection() {
    if (xds_connection_ != nullptr) {
      AssertionResult result = xds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      xds_connection_ = nullptr;
    }
  }

  IntegrationStreamDecoderPtr makeRequest(const std::string& cluster,
                                          const std::string& path = "/test/long/url") {
    return codec_client_->makeRequestWithBody(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", path},
                                       {":scheme", "http"},
                                       {":authority", "host"},
                                       {"x-envoy-downstream-service-cluster", cluster}},
        0);
  }

  void verifyResponse(IntegrationStreamDecoderPtr response, const std::string& expected_status,
                      size_t expected_body_size) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ(expected_status, response->headers().getStatusValue());
    EXPECT_EQ(expected_body_size, response->body().size());
  }
  void verifyResponse(IntegrationStreamDecoderPtr response, const std::string& expected_status,
                      size_t expected_body_size, const std::string& expected_limit,
                      const std::string& expected_remaining, const std::string& expected_reset) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ(expected_status, response->headers().getStatusValue());
    EXPECT_EQ(expected_body_size, response->body().size());
    EXPECT_THAT(
        response->headers(),
        ContainsHeader(
            Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
            expected_limit));
    EXPECT_THAT(response->headers(),
                ContainsHeader(Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get()
                                   .XRateLimitRemaining,
                               expected_remaining));
    EXPECT_THAT(
        response->headers(),
        ContainsHeader(
            Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitReset,
            expected_reset));
  }

  void sendAndVerifyRequest(const std::string& cluster, const std::string& expected_status,
                            size_t expected_body_size) {
    auto response = makeRequest(cluster);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, 1);
    verifyResponse(std::move(response), expected_status, expected_body_size);
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(0U, upstream_request_->bodyLength());
  }
  void sendAndVerifyRequest(const std::string& expected_limit,
                            const std::string& expected_remaining,
                            const std::string& expected_reset) {
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, 1);
    verifyResponse(std::move(response), "200", 0, expected_limit, expected_remaining,
                   expected_reset);
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(0U, upstream_request_->bodyLength());
  }
  void sendRateLimitedRequest(const std::string& cluster) {
    auto response = makeRequest(cluster);
    verifyResponse(std::move(response), "429",
                   18); // 18 is the expected body size for rate-limited responses.
  }
  void sendRateLimitedRequest(const std::string& expected_limit,
                              const std::string& expected_remaining,
                              const std::string& expected_reset) {
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);
    verifyResponse(std::move(response), "429", 18, expected_limit, expected_remaining,
                   expected_reset);
  }

  // Charges response usage at completion from the filter-level or per-route configuration.
  void testStreamDoneUsageLimitsSubsequentRequests(bool per_route) {
    if (per_route) {
      initializePerRouteFilter(std::string(stream_done_filter_config_));
    } else {
      initializeFilter(std::string(stream_done_filter_config_));
    }
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response = makeRequest("client");
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(
        Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-usage", "5"}}, false);
    upstream_request_->encodeData(1, true);
    verifyResponse(std::move(response), "200", 1, "6", "5", "0");
    // Response usage exhausts the descriptor budget before the next request.
    sendRateLimitedRequest("6", "0", "1000");
    EXPECT_EQ(1,
              test_server_->counter("http_local_rate_limiter.http_local_rate_limit.ok")->value());
    EXPECT_EQ(
        1,
        test_server_->counter("http_local_rate_limiter.http_local_rate_limit.enforced")->value());
  }

  static constexpr absl::string_view stream_done_filter_config_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  token_bucket:
    max_tokens: 100
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    default_value:
      numerator: 100
  filter_enforced:
    default_value:
      numerator: 100
  enable_x_ratelimit_headers: DRAFT_VERSION_03
  descriptors:
  - entries:
    - key: usage
      value: service
    token_bucket:
      max_tokens: 6
      tokens_per_fill: 1
      fill_interval: 1000s
  rate_limits:
  - actions:
    - generic_key:
        descriptor_key: usage
        descriptor_value: service
  - actions:
    - generic_key:
        descriptor_key: usage
        descriptor_value: service
    apply_on_stream_done: true
    hits_addend:
      format: "%RESP(x-usage)%"
)EOF";

  static constexpr absl::string_view cidr_exemption_filter_config_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  filter_enabled:
    default_value:
      numerator: 100
  filter_enforced:
    default_value:
      numerator: 100
  descriptors:
  - entries:
    - key: remote_address_match
      value: untrusted
    token_bucket:
      max_tokens: 1
      tokens_per_fill: 1
      fill_interval: 1000s
  rate_limits:
  - actions:
    - remote_address_match:
        descriptor_value: untrusted
        address_matcher:
          ranges:
          - address_prefix: 10.0.0.0
            prefix_len: 8
          invert_match: true
)EOF";

  static constexpr absl::string_view filter_config_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    runtime_key: local_rate_limit_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    runtime_key: local_rate_limit_enforced
    default_value:
      numerator: 100
      denominator: HUNDRED
  response_headers_to_add:
    - append_action: OVERWRITE_IF_EXISTS_OR_ADD
      header:
        key: x-local-rate-limit
        value: 'true'
  local_rate_limit_per_downstream_connection: {}
)EOF";

  static constexpr absl::string_view limit_header_filter_config_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  enableXRatelimitHeaders: DRAFT_VERSION_03
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 2
    fill_interval: 4s
  filter_enabled:
    runtime_key: local_rate_limit_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    runtime_key: local_rate_limit_enforced
    default_value:
      numerator: 100
      denominator: HUNDRED
  response_headers_to_add:
    - append_action: OVERWRITE_IF_EXISTS_OR_ADD
      header:
        key: x-local-rate-limit
        value: 'true'
  local_rate_limit_per_downstream_connection: {}
)EOF";

  static constexpr absl::string_view filter_config_with_blank_value_descriptor_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  max_dynamic_descriptors: {}
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    runtime_key: local_rate_limit_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    runtime_key: local_rate_limit_enforced
    default_value:
      numerator: 100
      denominator: HUNDRED
  response_headers_to_add:
    - append_action: OVERWRITE_IF_EXISTS_OR_ADD
      header:
        key: x-local-rate-limit
        value: 'true'
  descriptors:
  - entries:
    - key: client_cluster
    token_bucket:
      max_tokens: 1
      tokens_per_fill: 1
      fill_interval: 1000s
  rate_limits:
  - actions:  # any actions in here
    - request_headers:
        header_name: x-envoy-downstream-service-cluster
        descriptor_key: client_cluster
  local_rate_limit_per_downstream_connection: {}
)EOF";

  static constexpr absl::string_view filter_config_with_shadow_mode_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  max_dynamic_descriptors: {}
  token_bucket:
    max_tokens: 20
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    runtime_key: local_rate_limit_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    runtime_key: local_rate_limit_enforced
    default_value:
      numerator: 100
      denominator: HUNDRED
  response_headers_to_add:
    - append_action: OVERWRITE_IF_EXISTS_OR_ADD
      header:
        key: x-local-rate-limit
        value: 'true'
  descriptors:
  - entries:
    - key: client_cluster
    token_bucket:
      max_tokens: 1
      tokens_per_fill: 1
      fill_interval: 1000s
    shadow_mode: true
  rate_limits:
  - actions:  # any actions in here
    - request_headers:
        header_name: x-envoy-downstream-service-cluster
        descriptor_key: client_cluster
  local_rate_limit_per_downstream_connection: {}
)EOF";

  const std::string filter_config_with_local_cluster_rate_limit_ =
      R"EOF(
name: envoy.filters.http.local_ratelimit
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
  stat_prefix: http_local_rate_limiter
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    runtime_key: local_rate_limit_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    runtime_key: local_rate_limit_enforced
    default_value:
      numerator: 100
      denominator: HUNDRED
  response_headers_to_add:
    - append_action: OVERWRITE_IF_EXISTS_OR_ADD
      header:
        key: x-local-rate-limit
        value: 'true'
  local_cluster_rate_limit: {}
)EOF";

  const std::string initial_local_cluster_endpoints_ = R"EOF(
cluster_name: local_cluster
endpoints:
- lb_endpoints:
  - endpoint:
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 80
)EOF";

  const std::string update_local_cluster_endpoints_ = R"EOF(
cluster_name: local_cluster
endpoints:
- lb_endpoints:
  - endpoint:
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 80
  - endpoint:
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 81
)EOF";

  const std::string initial_route_config_ = R"EOF(
name: basic_routes
virtual_hosts:
- name: rds_vhost_1
  domains: ["*"]
  routes:
  - match:
      prefix: "/"
    route:
      cluster: cluster_0
    typed_per_filter_config:
      envoy.filters.http.local_ratelimit:
        "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
        stat_prefix: http_local_rate_limiter
        token_bucket:
          max_tokens: 1
          tokens_per_fill: 1
          fill_interval: 1000s
        filter_enabled:
          runtime_key: local_rate_limit_enabled
          default_value:
            numerator: 100
            denominator: HUNDRED
        filter_enforced:
          runtime_key: local_rate_limit_enforced
          default_value:
            numerator: 100
            denominator: HUNDRED
        response_headers_to_add:
          - append_action: OVERWRITE_IF_EXISTS_OR_ADD
            header:
              key: x-local-rate-limit
              value: 'true'
        local_rate_limit_per_downstream_connection: true
)EOF";

  const std::string update_route_config_ = R"EOF(
name: basic_routes
virtual_hosts:
- name: rds_vhost_1
  domains: ["*"]
  routes:
  - match:
      prefix: "/"
    route:
      cluster: cluster_0
    typed_per_filter_config:
      envoy.filters.http.local_ratelimit:
        "@type": type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit
        stat_prefix: http_local_rate_limiter
        token_bucket:
          max_tokens: 1
          tokens_per_fill: 1
          fill_interval: 1000s
        filter_enabled:
          runtime_key: local_rate_limit_enabled
          default_value:
            numerator: 100
            denominator: HUNDRED
        filter_enforced:
          runtime_key: local_rate_limit_enforced
          default_value:
            numerator: 100
            denominator: HUNDRED
        response_headers_to_add:
          - header:
              key: x-local-rate-limit
              value: 'true'
        local_rate_limit_per_downstream_connection: true
)EOF";
};

// TODO(#26236): Fix test suite for HTTP/3.
INSTANTIATE_TEST_SUITE_P(
    Protocols, LocalRateLimitFilterIntegrationTest,
    testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParamsWithoutHTTP3()),
    HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(LocalRateLimitFilterIntegrationTest, StreamDoneUsageLimitsSubsequentRequests) {
  testStreamDoneUsageLimitsSubsequentRequests(/*per_route=*/false);
}

TEST_P(LocalRateLimitFilterIntegrationTest, PerRouteStreamDoneUsageLimitsSubsequentRequests) {
  testStreamDoneUsageLimitsSubsequentRequests(/*per_route=*/true);
}

TEST_P(LocalRateLimitFilterIntegrationTest, PerRouteCidrExemptionWithoutDefaultTokenBucket) {
  initializePerRouteFilter(std::string(cidr_exemption_filter_config_));
  codec_client_ = makeHttpConnection(lookupPort("http"));

  const auto send_request = [this](const std::string& client_address, bool allowed) {
    auto headers = default_request_headers_;
    headers.setForwardedFor(client_address);
    auto response = codec_client_->makeHeaderOnlyRequest(headers);
    if (allowed) {
      waitForNextUpstreamRequest();
      upstream_request_->encodeHeaders(default_response_headers_, true);
    }
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(allowed ? "200" : "429", response->headers().getStatusValue());
  };

  send_request("192.0.2.1", true);
  send_request("192.0.2.1", false);
  send_request("10.1.2.3", true);
  send_request("10.1.2.3", true);
}

TEST_P(LocalRateLimitFilterIntegrationTest, DynamicDesciptorsBasicTest) {
  initializeFilter(fmt::format(filter_config_with_blank_value_descriptor_, 20, "false"));
  // filter is adding dynamic descriptors based on the request header
  // 'x-envoy-downstream-service-cluster' and the token bucket is set to 1 token per fill interval
  // of 1000s which means only one request is allowed per 1000s for each unique value of
  // 'x-envoy-downstream-service-cluster' header.

  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("foo", "200", 0);
  cleanupUpstreamAndDownstream();

  // 1 token is exhausted for 'foo' cluster, so the next request with the same cluster should be
  // rate limited.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("foo");
  cleanupUpstreamAndDownstream();

  // The next request with a different cluster, 'bar', should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("bar", "200", 0);
  cleanupUpstreamAndDownstream();

  // 1 token is exhausted for 'bar' cluster as well, so the next request with the same cluster
  // should be rate limited.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("bar");
  cleanupUpstreamAndDownstream();
}

TEST_P(LocalRateLimitFilterIntegrationTest, ShadowModeTest) {
  initializeFilter(fmt::format(filter_config_with_shadow_mode_, 20, "false"));
  // filter is adding dynamic descriptors based on the request header
  // 'x-envoy-downstream-service-cluster' and the token bucket is set to 1 token per fill interval
  // of 1000s which means only one request is allowed per 1000s for each unique value of
  // 'x-envoy-downstream-service-cluster' header.

  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("foo", "200", 0);
  cleanupUpstreamAndDownstream();

  // Since shadow mode is true, should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("foo", "200", 0);
  cleanupUpstreamAndDownstream();

  test_server_->waitForCounter("http_local_rate_limiter.http_local_rate_limit.shadow_mode", Eq(1));
  EXPECT_EQ(
      1,
      test_server_->counter("http_local_rate_limiter.http_local_rate_limit.shadow_mode")->value());

  // The next request with a different cluster, 'bar', should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("bar", "200", 0);
  cleanupUpstreamAndDownstream();

  // Since shadow mode is true, should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("bar", "200", 0);
  cleanupUpstreamAndDownstream();

  test_server_->waitForCounter("http_local_rate_limiter.http_local_rate_limit.shadow_mode", Eq(2));
  EXPECT_EQ(
      2,
      test_server_->counter("http_local_rate_limiter.http_local_rate_limit.shadow_mode")->value());
}

TEST_P(LocalRateLimitFilterIntegrationTest, DesciptorsBasicTestWithMinimumMaxDynamicDescriptors) {
  auto max_dynamic_descriptors = 1;
  initializeFilter(
      fmt::format(filter_config_with_blank_value_descriptor_, max_dynamic_descriptors, "false"));
  // filter is adding dynamic descriptors based on the request header
  // 'x-envoy-downstream-service-cluster' and the token bucket is set to 1 token per fill interval
  // of 1000s which means only one request is allowed per 1000s for each unique value of
  // 'x-envoy-downstream-service-cluster' header.

  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("foo", "200", 0);
  cleanupUpstreamAndDownstream();

  // 1 token is exhausted for 'foo' cluster, so the next request with the same cluster should be
  // rate limited.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("foo");
  cleanupUpstreamAndDownstream();

  // The next request with a different cluster, 'bar', should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("bar", "200", 0);
  cleanupUpstreamAndDownstream();

  // 1 token is exhausted for 'bar' cluster as well, so the next request with the same cluster
  // should be rate limited.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("bar");
  cleanupUpstreamAndDownstream();
}

TEST_P(LocalRateLimitFilterIntegrationTest, DenyRequestPerProcess) {
  initializeFilter(fmt::format(filter_config_, "false"));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());

  cleanupUpstreamAndDownstream();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  response = codec_client_->makeRequestWithBody(default_request_headers_, 0);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("429", response->headers().getStatusValue());
  EXPECT_EQ(18, response->body().size());

  // The stats are named after the filter's own stat prefix, which is also their tag, identically
  // in both stats modes.
  const std::string& prefix_tag = Config::TagNames::get().LOCAL_HTTP_RATELIMIT_PREFIX;
  Stats::TestUtil::expectStatTags(
      *test_server_, "http_local_rate_limiter.http_local_rate_limit.enabled",
      "http_local_rate_limit.enabled", {{prefix_tag, "http_local_rate_limiter"}});
  Stats::TestUtil::expectStatTags(
      *test_server_, "http_local_rate_limiter.http_local_rate_limit.rate_limited",
      "http_local_rate_limit.rate_limited", {{prefix_tag, "http_local_rate_limiter"}});
}

TEST_P(LocalRateLimitFilterIntegrationTest, DenyRequestWithinSameConnection) {
  initializeFilter(fmt::format(filter_config_, "true"));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());

  response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("429", response->headers().getStatusValue());
  EXPECT_EQ(18, response->body().size());
}

TEST_P(LocalRateLimitFilterIntegrationTest, HeaderTest) {
  initializeFilter(fmt::format(limit_header_filter_config_, "false"));

  // The first request should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("2", "1", "0");
  cleanupUpstreamAndDownstream();

  // Max tokens is 2, the second request should be allowed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendAndVerifyRequest("2", "0", "2");
  cleanupUpstreamAndDownstream();

  // The third request should be rate limited, x-ratelimit-reset should be 2s.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("2", "0", "2");
  cleanupUpstreamAndDownstream();

  // After 1s, the forth request should be rate limited, x-ratelimit-reset should be 1s.
  simTime().advanceTimeWait(std::chrono::seconds(1));
  codec_client_ = makeHttpConnection(lookupPort("http"));
  sendRateLimitedRequest("2", "0", "1");
}

TEST_P(LocalRateLimitFilterIntegrationTest, PermitRequestAcrossDifferentConnections) {
  initializeFilter(fmt::format(filter_config_, "true"));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());

  cleanupUpstreamAndDownstream();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());
}

TEST_P(LocalRateLimitFilterIntegrationTest, BasicTestPerRouteAndRds) {
  async_lb_ = false; // Fails due to the async client's body arriving before the host is selected.
  initializeFilterWithRds(fmt::format(filter_config_, true), "basic_routes", initial_route_config_);

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  // Update route config by RDS when request is sending. Test whether RDS can work normally.
  sendSotwDiscoveryResponse<envoy::config::route::v3::RouteConfiguration>(
      Config::TestTypeUrl::get().RouteConfiguration,
      {TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(update_route_config_)},
      "2");
  test_server_->waitForCounter("http.config_test.rds.basic_routes.update_success", Ge(2));

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());

  cleanupUpstreamAndDownstream();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  response = codec_client_->makeRequestWithBody(default_request_headers_, 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, 1);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, response->body().size());
  cleanupUpstreamAndDownstream();

  cleanUpXdsConnection();
}

TEST_P(LocalRateLimitFilterIntegrationTest, TestLocalClusterRateLimit) {
  async_lb_ = false; // Fails due to the async client's body arriving before the host is selected.
  initializeFilterWithLocalCluster(filter_config_with_local_cluster_rate_limit_,
                                   initial_local_cluster_endpoints_);

  auto share_provider_manager =
      test_server_->server()
          .singletonManager()
          .getTyped<Extensions::Filters::Common::LocalRateLimit::ShareProviderManager>(
              "local_ratelimit_share_provider_manager_singleton");
  ASSERT(share_provider_manager != nullptr);
  auto share_provider = share_provider_manager->getShareProvider({});

  test_server_->waitForGauge("cluster.local_cluster.membership_total", Eq(1));
  simTime().advanceTimeWait(std::chrono::milliseconds(1));

  EXPECT_EQ(1.0, share_provider->getTokensShareFactor());

  sendSotwDiscoveryResponse<envoy::config::endpoint::v3::ClusterLoadAssignment>(
      Config::TestTypeUrl::get().ClusterLoadAssignment,
      {TestUtility::parseYaml<envoy::config::endpoint::v3::ClusterLoadAssignment>(
          update_local_cluster_endpoints_)},
      "2");

  test_server_->waitForGauge("cluster.local_cluster.membership_total", Eq(2));
  simTime().advanceTimeWait(std::chrono::milliseconds(1));

  EXPECT_EQ(0.5, share_provider->getTokensShareFactor());

  cleanUpXdsConnection();
}

} // namespace
} // namespace Envoy
