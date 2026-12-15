#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/filters/http/grpc_stats/v3/config.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/thread_local_store.h"

#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

class GrpcStatsDirectResponseIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  GrpcStatsDirectResponseIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void SetUp() override {
    config_helper_.addConfigModifier(
        [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) -> void {
          auto* route_config = hcm.mutable_route_config();
          auto* route = route_config->mutable_virtual_hosts(0)->mutable_routes(0);
          route->mutable_match()->set_prefix("/");
          auto* direct_response = route->mutable_direct_response();
          direct_response->set_status(404);
          direct_response->mutable_body()->set_inline_string("not found");
        });

    const std::string filter =
        R"yaml(
            name: envoy.filters.http.grpc_stats
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.grpc_stats.v3.FilterConfig
              stats_for_all_methods: true
              enable_upstream_stats: true
        )yaml";
    config_helper_.prependFilter(filter);
    initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, GrpcStatsDirectResponseIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(GrpcStatsDirectResponseIntegrationTest, ConnectRequestToDirectResponse) {
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/anything"},
                                     {":scheme", "http"},
                                     {":authority", "127.0.0.1"},
                                     {"content-type", "application/connect+proto"}});

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("404", response->headers().getStatusValue());
  EXPECT_EQ("not found", response->body());
}

class GrpcStatsTagsIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                     public HttpIntegrationTest {
public:
  GrpcStatsTagsIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(IpVersions, GrpcStatsTagsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The gRPC request stats have the same flat names, tag-extracted names and tags whether the tags
// are derived by the legacy tag-extraction rules (IPv4) or supplied explicitly (IPv6).
TEST_P(GrpcStatsTagsIntegrationTest, StatsTagsAndNamesAreIdenticalInBothModes) {
  // Exercise both stats modes without doubling the test matrix: the two IP versions run the
  // server in different modes.
  const bool explicit_tags = GetParam() == Network::Address::IpVersion::v6;
  config_helper_.addRuntimeOverride("envoy.restart_features.enable_stats_explicit_tags",
                                    explicit_tags ? "true" : "false");
  config_helper_.prependFilter(R"yaml(
            name: envoy.filters.http.grpc_stats
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.grpc_stats.v3.FilterConfig
              stats_for_all_methods: true
        )yaml");
  initialize();

  // Sanity check that the parameterized mode really took effect; otherwise both IP versions
  // would silently be exercising the same thing.
  auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->useExplicitTags(), explicit_tags);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/svcname/Method"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"content-type", "application/grpc"}});
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{
          {":status", "200"}, {"content-type", "application/grpc"}, {"grpc-status", "0"}},
      true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Checks a counter's flat name, tag-extracted name and tags.
  auto expect_stat = [this](const std::string& name, const std::string& tag_extracted_name,
                            std::vector<std::pair<std::string, std::string>> expected_tags) {
    const Stats::CounterSharedPtr counter = test_server_->counter(name);
    ASSERT_NE(counter, nullptr) << "no counter named '" << name << "'";
    EXPECT_EQ(counter->tagExtractedName(), tag_extracted_name) << " for stat '" << name << "'";
    std::vector<std::pair<std::string, std::string>> actual_tags;
    for (const Stats::Tag& tag : counter->tags()) {
      actual_tags.emplace_back(tag.name_, tag.value_);
    }
    std::sort(actual_tags.begin(), actual_tags.end());
    std::sort(expected_tags.begin(), expected_tags.end());
    EXPECT_EQ(actual_tags, expected_tags) << " for stat '" << name << "'";
  };

  const std::vector<std::pair<std::string, std::string>> tags{
      {"envoy.cluster_name", "cluster_0"},
      {"envoy.grpc_bridge_service", "svcname"},
      {"envoy.grpc_bridge_method", "Method"}};
  expect_stat("cluster.cluster_0.grpc.svcname.Method.success", "cluster.grpc.success", tags);
  expect_stat("cluster.cluster_0.grpc.svcname.Method.total", "cluster.grpc.total", tags);
  expect_stat("cluster.cluster_0.grpc.svcname.Method.0", "cluster.grpc.0", tags);
}

class GrpcStatsMirrorIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                       public HttpIntegrationTest {
public:
  GrpcStatsMirrorIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam()) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
    autonomous_upstream_ = true;
    setUpstreamCount(2);
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, GrpcStatsMirrorIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(GrpcStatsMirrorIntegrationTest, RecordsMirroredTrafficForShadowCluster) {
  config_helper_.prependFilter(R"yaml(
            name: envoy.filters.http.grpc_stats
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.grpc_stats.v3.FilterConfig
              stats_for_all_methods: true
        )yaml");
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
    cluster->CopyFrom(bootstrap.static_resources().clusters(0));
    cluster->set_name("cluster_1");
    ConfigHelper::setHttp2(*cluster);

    auto& protocol_options_any = (*cluster->mutable_typed_extension_protocol_options())
        ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"];
    auto protocol_options =
        MessageUtil::anyConvert<ConfigHelper::HttpProtocolOptions>(protocol_options_any);
    auto* grpc_stats = protocol_options.add_http_filters();
    grpc_stats->set_name("envoy.filters.http.grpc_stats");
    envoy::extensions::filters::http::grpc_stats::v3::FilterConfig grpc_stats_config;
    grpc_stats_config.mutable_stats_for_all_methods()->set_value(true);
    std::ignore = grpc_stats->mutable_typed_config()->PackFrom(grpc_stats_config);

    auto* upstream_codec = protocol_options.add_http_filters();
    upstream_codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = upstream_codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = protocol_options_any.PackFrom(protocol_options);
  });
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_route_config()
            ->mutable_virtual_hosts(0)
            ->mutable_routes(0)
            ->mutable_route()
            ->add_request_mirror_policies()
            ->set_cluster("cluster_1");
      });
  initialize();

  for (auto& upstream : fake_upstreams_) {
    auto* autonomous_upstream = static_cast<AutonomousUpstream*>(upstream.get());
    autonomous_upstream->setResponseHeaders(
        std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl(
            {{":status", "200"}, {"content-type", "application/grpc"}})));
    autonomous_upstream->setResponseTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
        Http::TestResponseTrailerMapImpl({{"grpc-status", "0"}})));
  }

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"},
                                                       {":path", "/svcname/Method"},
                                                       {":scheme", "http"},
                                                       {":authority", "sni.lyft.com"},
                                                       {"content-type", "application/grpc"}};
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  test_server_->waitForCounter("cluster.cluster_1.grpc.svcname.Method.total", testing::Eq(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.grpc.svcname.Method.total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.grpc.svcname.Method.success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.grpc.svcname.Method.total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.grpc.svcname.Method.success")->value());

  static_cast<AutonomousUpstream*>(fake_upstreams_[1].get())
      ->setResponseTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
          Http::TestResponseTrailerMapImpl({{"grpc-status", "7"}})));
  auto second_response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(second_response->waitForEndStream());
  EXPECT_EQ("200", second_response->headers().getStatusValue());

  test_server_->waitForCounter("cluster.cluster_1.grpc.svcname.Method.failure", testing::Eq(1));
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.grpc.svcname.Method.total")->value());
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.grpc.svcname.Method.success")->value());
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_1.grpc.svcname.Method.total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.grpc.svcname.Method.success")->value());
}

} // namespace
} // namespace Envoy
