#include "envoy/extensions/filters/http/mcp_json_rest_bridge/v3/mcp_json_rest_bridge.pb.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/http/mcp_json_rest_bridge/mcp_json_rest_bridge_filter.h"

#include "test/mocks/http/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"
#include "ocpdiag/core/testing/status_matchers.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace McpJsonRestBridge {
namespace {

using ::Envoy::StatusHelpers::HasStatus;
using ::testing::HasSubstr;

using testing::_;
using testing::Eq;
using testing::Return;

class EndpointKeyedFilteringTest : public testing::Test {
public:
  absl::Status setupRouteConfig(const std::string& yaml_config) {
    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
        proto_config;
    TestUtility::loadFromYaml(yaml_config, proto_config);

    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge filter_proto;
    absl::StatusOr<McpJsonRestBridgeFilterConfigSharedPtr> filter_config_or =
        McpJsonRestBridgeFilterConfig::create(filter_proto);
    if (!filter_config_or.ok()) {
      return filter_config_or.status();
    }
    filter_config_ = filter_config_or.value();
    absl::StatusOr<McpJsonRestBridgePerRouteConfigSharedPtr> per_route_config_or =
        McpJsonRestBridgePerRouteConfig::create(proto_config);
    if (!per_route_config_or.ok()) {
      return per_route_config_or.status();
    }
    per_route_config_ = per_route_config_or.value();

    recreateFilter();
    return absl::OkStatus();
  }

  void recreateFilter() {
    filter_ = std::make_unique<McpJsonRestBridgeFilter>(filter_config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);

    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    EXPECT_CALL(encoder_callbacks_, responseHeaders())
        .WillRepeatedly(Return(Http::ResponseHeaderMapOptRef(response_headers_)));
    EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillRepeatedly(Return(per_route_config_.get()));
  }

  McpJsonRestBridgeFilterConfigSharedPtr filter_config_;
  std::shared_ptr<McpJsonRestBridgePerRouteConfig> per_route_config_;
  std::unique_ptr<McpJsonRestBridgeFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
};

TEST_F(EndpointKeyedFilteringTest, PrecedenceFourStepMatching) {
  // We configure 4 different ServerToolConfig blocks representing the 4 matching precedence tiers:
  // 1. Exact match (a.com, /mcp)
  // 2. Host match (a.com, "")
  // 3. Path match ("", /mcp)
  // 4. Global match ("", "")
  ASSERT_OK(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: tool_exact
        http_rule:
          get: "/exact"
        tool_list_config:
          description: "Exact"
    default_server_info:
      host: "a.com"
      path: "/mcp"
    tool_list_local: {}
  - tools:
      - name: tool_host_only
        http_rule:
          get: "/host_only"
        tool_list_config:
          description: "Host Only"
    default_server_info:
      host: "a.com"
    tool_list_local: {}
  - tools:
      - name: tool_path_only
        http_rule:
          get: "/path_only"
        tool_list_config:
          description: "Path Only"
    default_server_info:
      path: "/mcp"
    tool_list_local: {}
                              )yaml"));

  // Case 1: Exact match request (a.com, /mcp)
  // Should return tool_exact, tool_host_only, tool_path_only, and tool_global (via precedence
  // merging).
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "a.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    filter_->decodeHeaders(request_headers_, false);

    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::OK, _, _, _, _))
        .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
          auto resp = nlohmann::json::parse(body);
          auto tools = resp["result"]["tools"];
          EXPECT_EQ(tools.size(), 3);

          EXPECT_EQ(tools[0]["name"], "tool_exact");
          EXPECT_EQ(tools[1]["name"], "tool_host_only");
          EXPECT_EQ(tools[2]["name"], "tool_path_only");
        });

    Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":1,"method":"tools/list"})json");
    filter_->decodeData(body, true);
  }

  // Case 2: Host match fallback.
  // The filter intercepts requests on the "/mcp" path, so path-based matching
  // is performed on "/mcp" (either exact or wildcard).
  // Testing with a different host (b.com) ensures it falls back to matching only
  // path-specific and global configurations.
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "b.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    filter_->decodeHeaders(request_headers_, false);

    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::OK, _, _, _, _))
        .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
          auto resp = nlohmann::json::parse(body);
          auto tools = resp["result"]["tools"];
          EXPECT_EQ(tools.size(), 1);
          EXPECT_EQ(tools[0]["name"], "tool_path_only");
        });

    Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":2,"method":"tools/list"})json");
    filter_->decodeData(body, true);
  }
}

TEST_F(EndpointKeyedFilteringTest, DuplicateEndpointConfigReturnsError) {
  EXPECT_THAT(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: tool_one
        http_rule:
          get: "/one"
    default_server_info:
      host: "a.com"
      path: "/mcp"
  - tools:
      - name: tool_two
        http_rule:
          get: "/two"
    default_server_info:
      host: "a.com"
      path: "/mcp"
)yaml"),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("Duplicate endpoint config for host/path: a.com, /mcp")));

  // An empty default_server_info defaults to ("", "/mcp"), which collides with
  // an explicit path: "/mcp" entry.
  EXPECT_THAT(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: tool_path_only
        http_rule:
          get: "/path_only"
    default_server_info:
      path: "/mcp"
  - tools:
      - name: tool_default
        http_rule:
          get: "/default"
)yaml"),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("Duplicate endpoint config for host/path: , /mcp")));

  // Two entries with empty default_server_info both default to ("", "/mcp")
  // and collide with each other.
  EXPECT_THAT(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: tool_default_one
        http_rule:
          get: "/default_one"
  - tools:
      - name: tool_default_two
        http_rule:
          get: "/default_two"
)yaml"),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("Duplicate endpoint config for host/path: , /mcp")));
}

TEST_F(EndpointKeyedFilteringTest, ToolCallUsesPrecedenceMatching) {
  ASSERT_OK(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: tool_name
        http_rule:
          get: "/exact"
    default_server_info:
      host: "a.com"
      path: "/mcp"
  - tools:
      - name: tool_name
        http_rule:
          get: "/global"
                              )yaml"));

  // Exact match request (a.com, /mcp) should select /exact route
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "a.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    filter_->decodeHeaders(request_headers_, false);

    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    Buffer::OwnedImpl body(
        R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tool_name","arguments":{}}})json");
    filter_->decodeData(body, true);

    EXPECT_EQ(request_headers_.getPathValue(), "/exact");
  }

  // Global fallback request (b.com, /mcp) should select /global route
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "b.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    filter_->decodeHeaders(request_headers_, false);

    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    Buffer::OwnedImpl body(
        R"json({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"tool_name","arguments":{}}})json");
    filter_->decodeData(body, true);

    EXPECT_EQ(request_headers_.getPathValue(), "/global");
  }
}

TEST_F(EndpointKeyedFilteringTest, TextContentStreamingEnabledReturnsFalse) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge filter_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  tools:
    - name: tool_no_stream
      http_rule:
        get: "/no_stream"
  default_server_info:
    host: "a.com"
    path: "/mcp"
)yaml",
                            filter_proto);

  ASSERT_OK_AND_ASSIGN(auto filter_config, McpJsonRestBridgeFilterConfig::create(filter_proto));

  EXPECT_FALSE(filter_config->textContentStreamingEnabled("tool_no_stream", "a.com", "/mcp"));
  EXPECT_FALSE(filter_config->textContentStreamingEnabled("non_existent_tool", "a.com", "/mcp"));

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: tool_no_stream
        http_rule:
          get: "/no_stream"
    default_server_info:
      host: "a.com"
      path: "/mcp"
)yaml",
                            route_proto);

  ASSERT_OK_AND_ASSIGN(auto per_route_config, McpJsonRestBridgePerRouteConfig::create(route_proto));

  EXPECT_FALSE(per_route_config->textContentStreamingEnabled("tool_no_stream", "a.com", "/mcp"));
  EXPECT_FALSE(per_route_config->textContentStreamingEnabled("non_existent_tool", "a.com", "/mcp"));
}

TEST_F(EndpointKeyedFilteringTest, PerRouteToolListLocalReturnsFalse) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: tool_name
        http_rule:
          get: "/some_rule"
    default_server_info:
      host: "a.com"
      path: "/mcp"
)yaml",
                            route_proto);

  ASSERT_OK_AND_ASSIGN(auto per_route_config, McpJsonRestBridgePerRouteConfig::create(route_proto));

  EXPECT_FALSE(per_route_config->toolListLocal("a.com", "/mcp"));
  EXPECT_FALSE(per_route_config->toolListLocal("b.com", "/other"));
}

TEST_F(EndpointKeyedFilteringTest, CustomAndDefaultEndpointPathMatching) {
  ASSERT_OK(setupRouteConfig(R"yaml(
tool_config:
  - tools:
      - name: custom_tool
        http_rule:
          get: "/custom_response"
    default_server_info:
      host: "a.com"
      path: "/custom_path"
  - tools:
      - name: default_tool
        http_rule:
          get: "/default_response"
                              )yaml"));

  // Case 1: Match the specific path "/custom_path" with host "a.com" (verifying port stripping
  // works)
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/custom_path"},
                        {":authority", "a.com:8080"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, false),
              Http::FilterHeadersStatus::StopIteration);

    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    Buffer::OwnedImpl body(
        R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"custom_tool","arguments":{}}})json");
    filter_->decodeData(body, true);

    EXPECT_EQ(request_headers_.getPathValue(), "/custom_response");
  }

  // Case 2: Match the default path "/mcp" via the global default config (which was registered as
  // {"", "/mcp"})
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "b.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, false),
              Http::FilterHeadersStatus::StopIteration);

    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    Buffer::OwnedImpl body(
        R"json({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"default_tool","arguments":{}}})json");
    filter_->decodeData(body, true);

    EXPECT_EQ(request_headers_.getPathValue(), "/default_response");
  }

  // Case 3: A request with path "/unconfigured_path" should be bypassed / passed through
  {
    request_headers_ = {{":method", "POST"},
                        {":path", "/unconfigured_path"},
                        {":authority", "a.com"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    recreateFilter();
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, false), Http::FilterHeadersStatus::Continue);
  }
}

TEST_F(EndpointKeyedFilteringTest, ToolListLocalCacheConfigPrecedenceAndFallbacks) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge
      filter_proto_no_local;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  tools:
    - name: tool_no_local
      http_rule:
        get: "/no_local"
  default_server_info:
    host: "a.com"
    path: "/mcp"
)yaml",
                            filter_proto_no_local);
  ASSERT_OK_AND_ASSIGN(auto filter_config_no_local,
                       McpJsonRestBridgeFilterConfig::create(filter_proto_no_local));
  EXPECT_EQ(filter_config_no_local->toolListLocalCacheConfig("a.com", "/mcp").ttl_ms, 0);
  EXPECT_EQ(filter_config_no_local->toolListLocalCacheConfig("a.com", "/mcp").scope, "public");
  EXPECT_EQ(filter_config_no_local->toolListLocalCacheConfig("b.com", "/other").ttl_ms, 0);
  EXPECT_EQ(filter_config_no_local->toolListLocalCacheConfig("b.com", "/other").scope, "public");

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: tool_exact_no_local
        http_rule:
          get: "/exact_no_local"
    default_server_info:
      host: "no_local.com"
      path: "/mcp"
  - tools:
      - name: tool_exact_inherit
        http_rule:
          get: "/exact_inherit"
    default_server_info:
      host: "inherit.com"
      path: "/mcp"
    tool_list_local: {}
  - tools:
      - name: tool_exact_reset
        http_rule:
          get: "/exact_reset"
    default_server_info:
      host: "reset.com"
      path: "/mcp"
    tool_list_local:
      cache_config: {}
  - tools:
      - name: tool_exact
        http_rule:
          get: "/exact"
    default_server_info:
      host: "a.com"
      path: "/mcp"
    tool_list_local:
      cache_config:
        ttl: 10s
        cache_scope: CACHE_SCOPE_PRIVATE
  - tools:
      - name: tool_host_only
        http_rule:
          get: "/host_only"
    default_server_info:
      host: "a.com"
    tool_list_local:
      cache_config:
        ttl: 20s
        cache_scope: CACHE_SCOPE_PUBLIC
  - tools:
      - name: tool_path_only
        http_rule:
          get: "/path_only"
    default_server_info:
      path: "/mcp"
    tool_list_local:
      cache_config:
        ttl: 30s
        cache_scope: CACHE_SCOPE_PRIVATE
  - tools:
      - name: tool_global
        http_rule:
          get: "/global"
    default_server_info:
      path: "/global_only"
)yaml",
                            route_proto);

  ASSERT_OK_AND_ASSIGN(auto per_route_config, McpJsonRestBridgePerRouteConfig::create(route_proto));

  // Exact match (a.com, /mcp) uses the tool_list_local configured on (a.com, /mcp).
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/mcp").ttl_ms, 10000);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/mcp").scope, "private");

  // Host-only match (a.com, /other) falls back to (a.com, "").
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/other").ttl_ms, 20000);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/other").scope, "public");

  // When exact tier (no_local.com, /mcp) does not have tool_list_local, falls back to ("", /mcp).
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("no_local.com", "/mcp").ttl_ms, 30000);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("no_local.com", "/mcp").scope, "private");

  // When exact tier (inherit.com, /mcp) has tool_list_local without cache_config, inherits from
  // ("", /mcp).
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("inherit.com", "/mcp").ttl_ms, 30000);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("inherit.com", "/mcp").scope, "private");

  // When exact tier (reset.com, /mcp) explicitly sets an empty cache_config: {}, overrides
  // ("", /mcp) and resets to defaults.
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("reset.com", "/mcp").ttl_ms, 0);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("reset.com", "/mcp").scope, "public");

  // When no matching tier has tool_list_local, returns 0 and "public".
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("unmatched.com", "/unmatched").ttl_ms, 0);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("unmatched.com", "/unmatched").scope,
            "public");
}

TEST_F(EndpointKeyedFilteringTest, ToolListLocalWithoutCacheConfigUsesDefaults) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge filter_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  tools:
    - name: tool_local
      http_rule:
        get: "/local"
  default_server_info:
    host: "a.com"
    path: "/mcp"
  tool_list_local: {}
)yaml",
                            filter_proto);
  ASSERT_OK_AND_ASSIGN(auto filter_config, McpJsonRestBridgeFilterConfig::create(filter_proto));
  EXPECT_EQ(filter_config->toolListLocalCacheConfig("a.com", "/mcp").ttl_ms, 0);
  EXPECT_EQ(filter_config->toolListLocalCacheConfig("a.com", "/mcp").scope, "public");

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: tool_local
        http_rule:
          get: "/local"
    default_server_info:
      host: "a.com"
      path: "/mcp"
    tool_list_local: {}
)yaml",
                            route_proto);
  ASSERT_OK_AND_ASSIGN(auto per_route_config, McpJsonRestBridgePerRouteConfig::create(route_proto));
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/mcp").ttl_ms, 0);
  EXPECT_EQ(per_route_config->toolListLocalCacheConfig("a.com", "/mcp").scope, "public");
}

} // namespace
} // namespace McpJsonRestBridge
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
