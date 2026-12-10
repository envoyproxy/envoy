#include <string>

#include "envoy/extensions/filters/http/ai_protocol_manager/v3/ai_protocol_manager.pb.h"

#include "test/integration/http_integration.h"

#include "nlohmann/json.hpp"

namespace Envoy {
namespace {

constexpr absl::string_view AnthropicPayload =
    R"({"model":"claude","max_tokens":8,"messages":[{"role":"user","content":"hi"}]})";

class SchemaValidationIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                        public HttpIntegrationTest {
public:
  SchemaValidationIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  // The route declares an AI endpoint without naming its API, or with declare_route false, nothing.
  void initializeFilters(bool with_filter_state, bool fail_open = false,
                         bool declare_route = true) {
    if (declare_route) {
      config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
        envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManagerPerRoute
            per_route;
        per_route.mutable_request();
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        std::ignore =
            (*route->mutable_typed_per_filter_config())["envoy.filters.http.ai_protocol_manager"]
                .PackFrom(per_route);
      });
    }

    config_helper_.prependFilter(fmt::format(R"EOF(
name: envoy.filters.http.ai_protocol_manager
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.ai_protocol_manager.v3.AiProtocolManager
  request_handling:
    parse_unconfigured_routes: {}
  filters:
  - name: envoy.http.ai_filters.schema_validation
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.ai_filters.schema_validation.v3.SchemaValidation
      fail_open: {}
)EOF",
                                             !declare_route, fail_open));

    if (with_filter_state) {
      config_helper_.prependFilter(R"EOF(
name: envoy.filters.http.set_filter_state
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.set_filter_state.v3.Config
  on_request_headers:
  - object_key: envoy.ai.llm_protocol.request
    format_string:
      text_format_source:
        inline_string: "%REQ(x-llm-api)%"
)EOF");
    }

    initialize();
  }

  IntegrationStreamDecoderPtr sendRequest(absl::string_view path, absl::string_view payload,
                                          absl::string_view llm_api = "") {
    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {":path", std::string(path)},
                                           {":scheme", "http"},
                                           {":authority", "host"},
                                           {"content-type", "application/json"}};
    if (!llm_api.empty()) {
      headers.addCopy("x-llm-api", std::string(llm_api));
    }
    codec_client_ = makeHttpConnection(lookupPort("http"));
    return codec_client_->makeRequestWithBody(headers, std::string(payload));
  }

  void expectForwarded(IntegrationStreamDecoderPtr response, absl::string_view payload) {
    waitForNextUpstreamRequest();
    EXPECT_EQ(nlohmann::json::parse(upstream_request_->body().toString()),
              nlohmann::json::parse(payload));
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  void expectRejected(IntegrationStreamDecoderPtr response) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("400", response->headers().getStatusValue());
    test_server_->waitForCounter("ai_protocol_manager.schema_validation.invalid", testing::Eq(1));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SchemaValidationIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(SchemaValidationIntegrationTest, DetectedApiPayloadIsForwarded) {
  initializeFilters(/*with_filter_state=*/false);
  expectForwarded(sendRequest("/v1/messages", AnthropicPayload), AnthropicPayload);
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.valid", testing::Eq(1));
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.llm_protocol_detected",
                               testing::Eq(1));
}

TEST_P(SchemaValidationIntegrationTest, DetectedApiViolationIsRejected) {
  initializeFilters(/*with_filter_state=*/false);
  expectRejected(sendRequest("/v1/messages", R"({"model":"claude","messages":[]})"));
}

TEST_P(SchemaValidationIntegrationTest, FailOpenForwardsAViolation) {
  initializeFilters(/*with_filter_state=*/false, /*fail_open=*/true);
  const std::string payload = R"({"model":"claude","messages":[]})";
  expectForwarded(sendRequest("/v1/messages", payload), payload);
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.invalid", testing::Eq(1));
}

// A dynamic forward proxy's catch-all route declares nothing; schema validation detects the API.
TEST_P(SchemaValidationIntegrationTest, UnconfiguredRouteDetectsTheApi) {
  initializeFilters(/*with_filter_state=*/false, /*fail_open=*/false, /*declare_route=*/false);
  expectForwarded(sendRequest("/v1/messages", AnthropicPayload), AnthropicPayload);
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.valid", testing::Eq(1));
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.llm_protocol_detected",
                               testing::Eq(1));
}

TEST_P(SchemaValidationIntegrationTest, UnconfiguredRouteRejectsADetectedApiViolation) {
  initializeFilters(/*with_filter_state=*/false, /*fail_open=*/false, /*declare_route=*/false);
  expectRejected(sendRequest("/v1/messages", R"({"model":"claude","messages":[]})"));
}

// The same route carries the provider's other endpoints, which are left alone.
TEST_P(SchemaValidationIntegrationTest, UnconfiguredRouteForwardsAnotherEndpoint) {
  initializeFilters(/*with_filter_state=*/false, /*fail_open=*/false, /*declare_route=*/false);
  const std::string payload =
      R"({"model":"claude","system":"be terse","messages":[{"role":"user","content":"hi"}]})";
  expectForwarded(sendRequest("/v1/messages/count_tokens", payload), payload);
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.skipped", testing::Eq(1));
  EXPECT_EQ(
      test_server_->counter("ai_protocol_manager.schema_validation.llm_protocol_detected")->value(),
      0);
}

// Vertex AI serves Claude over `:streamRawPredict` with `anthropic_version` in the body and the
// model in the path.
TEST_P(SchemaValidationIntegrationTest, UnconfiguredRouteDetectsVertexAnthropicPayload) {
  initializeFilters(/*with_filter_state=*/false, /*fail_open=*/false, /*declare_route=*/false);
  const std::string payload =
      R"({"anthropic_version":"vertex-2023-10-16","stream":true,"max_tokens":1024,)"
      R"("messages":[{"role":"user","content":"hi"}]})";
  expectForwarded(sendRequest("/v1/projects/p/locations/us-central1/publishers/anthropic/models/"
                              "claude-sonnet-4-5:streamRawPredict",
                              payload),
                  payload);
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.valid", testing::Eq(1));
  test_server_->waitForCounter("ai_protocol_manager.schema_validation.llm_protocol_detected",
                               testing::Eq(1));
}

// set_filter_state builds the core's filter state object from its enum-value name. The payload is
// valid Chat Completions, as the path would have detected, so only Anthropic rejects it.
TEST_P(SchemaValidationIntegrationTest, FilterStateNamesTheApi) {
  initializeFilters(/*with_filter_state=*/true);
  expectRejected(sendRequest("/v1/chat/completions",
                             R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}]})",
                             "ANTHROPIC_MESSAGES"));
  EXPECT_EQ(
      test_server_->counter("ai_protocol_manager.schema_validation.llm_protocol_detected")->value(),
      0);
}

} // namespace
} // namespace Envoy
