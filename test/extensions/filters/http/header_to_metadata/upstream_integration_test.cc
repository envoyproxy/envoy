#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "test/integration/http_integration.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace HeaderToMetadataFilter {
namespace {

class HeaderToMetadataUpstreamIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  HeaderToMetadataUpstreamIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void initialize() override {
    setUpstreamProtocol(Http::CodecType::HTTP1);
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* retry_policy = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route()
                                   ->mutable_retry_policy();
          retry_policy->set_retry_on("5xx");
          retry_policy->mutable_num_retries()->set_value(1);
        });

    // prependFilter inserts at the front, so the upstream filter chain order is:
    // header_mutation -> header_to_metadata -> upstream_codec.
    // On the response path (reverse order), header_to_metadata runs before header_mutation.
    config_helper_.prependFilter(R"EOF(
name: envoy.filters.http.header_to_metadata
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.header_to_metadata.v3.Config
  response_rules:
  - header: x-upstream-marker
    on_header_present:
      metadata_namespace: test.upstream
      key: marker_present
      value: "true"
      type: STRING
    on_header_missing:
      metadata_namespace: test.upstream
      key: marker_present
      value: "false"
      type: STRING
)EOF",
                                 /*downstream=*/false);
    config_helper_.prependFilter(R"EOF(
name: envoy.filters.http.header_mutation
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.header_mutation.v3.HeaderMutation
  mutations:
    response_mutations:
    - remove: "x-upstream-marker"
)EOF",
                                 /*downstream=*/false);
    useAccessLog("%DYNAMIC_METADATA(test.upstream:marker_present)%");
    HttpIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, HeaderToMetadataUpstreamIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(HeaderToMetadataUpstreamIntegrationTest, ResponseHeaderCapturedBeforeUpstreamMutation) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-upstream-marker", "yes"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_TRUE(response->headers().get(Http::LowerCaseString("x-upstream-marker")).empty());
  EXPECT_EQ("true", waitForAccessLog(access_log_name_));
}

TEST_P(HeaderToMetadataUpstreamIntegrationTest, RetryOverwritesMetadataViaOnHeaderMissing) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // First attempt sets marker_present to "true" on the shared downstream StreamInfo.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "503"}, {"x-upstream-marker", "yes"}}, true);

  // Retry attempt omits the header and must reset marker_present to "false".
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("false", waitForAccessLog(access_log_name_));
}

} // namespace
} // namespace HeaderToMetadataFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
