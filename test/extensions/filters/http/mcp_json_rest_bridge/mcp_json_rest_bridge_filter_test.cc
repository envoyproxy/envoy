#include "envoy/extensions/filters/http/mcp_json_rest_bridge/v3/mcp_json_rest_bridge.pb.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/http/mcp_json_rest_bridge/mcp_json_rest_bridge_filter.h"

#include "test/mocks/http/mocks.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp" // IWYU pragma: keep
#include "ocpdiag/core/testing/status_matchers.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace McpJsonRestBridge {
namespace {

using testing::_;
using testing::Eq;
using testing::Return;
using testing::SizeIs;
using testing::StrEq;

class McpJsonRestBridgeFilterTest : public testing::Test {
public:
  void SetUp() override {
    TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
tool_config:
  tools:
    - name: create_api_key
      http_rule:
        post: "/v1/{parent=projects/*}/apiKeys"
        body: key
    - name: list_api_keys
      http_rule:
        get: "/v1/{parent=projects/*}/apiKeys"
        bindings:
          - type: HEADER
            name: "header"
            argument_path: "header"
          - type: HEADER
            name: "header_2"
            argument_path: "header_2"
          - type: COOKIE
            name: "cookie"
            argument_path: "cookie"
          - type: COOKIE
            name: "cookie_2"
            argument_path: "cookie_2"
    - name: get_api_key
      http_rule:
        get: "/v1/apiKeys"
  tool_list_http_rule:
    get: "/discovery/v1/service/foo.googleapis.com/mcptools"
)yaml",
                              proto_config_);
  }

  absl::Status makeFilter() {
    absl::StatusOr<McpJsonRestBridgeFilterConfigSharedPtr> config_or =
        McpJsonRestBridgeFilterConfig::create(proto_config_);
    if (!config_or.ok()) {
      return config_or.status();
    }
    config_ = config_or.value();
    filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    ON_CALL(decoder_callbacks_, filterConfigName())
        .WillByDefault(Return("envoy.filters.http.mcp_json_rest_bridge"));
    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    EXPECT_CALL(encoder_callbacks_, responseHeaders())
        .WillRepeatedly(Return(Http::ResponseHeaderMapOptRef(response_headers_)));
    return absl::OkStatus();
  }

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config_;
  McpJsonRestBridgeFilterConfigSharedPtr config_;
  std::unique_ptr<McpJsonRestBridgeFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
};

TEST_F(McpJsonRestBridgeFilterTest, InitializeRequestReturnsServerInfoLocalResponse) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  // It should return StopIteration because body is needed for POST requests.
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"id":0,"jsonrpc":"2.0","result":{"capabilities":{"tools":{"listChanged":false}},"protocolVersion":"2025-06-18","serverInfo":{"name":"test-host","version":"1.0.0"}}})json"),
          _, _, _));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})json");

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "initialize",
    "params": {
      "protocolVersion": "2025-06-18"
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  // Decoding data triggers parse and handles 'initialize' method, sending local reply.
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body("initialize response");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, NotMcpRequestResponsePassThrough) {
  ASSERT_OK(makeFilter());

  // Request URL not started with /mcp (or query params) should pass through.
  request_headers_ = {{":path", "/mcp/foo"}};

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp/foo"));
  EXPECT_EQ(nlohmann::json::parse(body.toString()),
            nlohmann::json::parse(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json"));

  response_headers_ = {{"content-type", "text/plain"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("text/plain"));

  Buffer::OwnedImpl response_body("test response");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_body.toString(), StrEq("test response"));
}

TEST_F(McpJsonRestBridgeFilterTest, NotificationsInitializedMethodReturnsAcceptedHttpCode) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  // It should return StopIteration because body is needed for POST requests.
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::Accepted), StrEq(""), _, _,
                             StrEq("mcp_json_rest_bridge_filter_initialize_ack")));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "notifications/initialized"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteOnlyNoOpMode) {
  proto_config_.set_per_route_only(true);
  ASSERT_OK(makeFilter());

  // With per_route_only enabled and no per-route config, a request to "/mcp" should pass through
  // instead of matching the hardcoded fallback path.
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteOnlyWithEmptyPerRouteConfigMatchesFallback) {
  proto_config_.set_per_route_only(true);
  ASSERT_OK(makeFilter());

  // Add an empty per route config (which sets up the /mcp fallback)
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  ASSERT_OK_AND_ASSIGN(auto per_route_config,
                       McpJsonRestBridgePerRouteConfig::create(per_route_proto));

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config.get()));

  // Since per-route config is present, per_route_only does not skip it. The empty per-route config
  // has a fallback to /mcp, so it should match.
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteOnlyWithExplicitPerRouteConfigWorks) {
  proto_config_.set_per_route_only(true);
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  auto* tool_config = per_route_proto.add_tool_config();
  tool_config->mutable_default_server_info()->set_path("/explicit_mcp");
  ASSERT_OK_AND_ASSIGN(auto per_route_config,
                       McpJsonRestBridgePerRouteConfig::create(per_route_proto));

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config.get()));

  request_headers_ = {{":method", "POST"},
                      {":path", "/explicit_mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::Accepted), StrEq(""), _, _,
                             StrEq("mcp_json_rest_bridge_filter_initialize_ack")));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, MissingMethodFieldReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::OK),
                     StrEq(R"json({"code":-32600,"message":"Missing MCP method field"})json"), _, _,
                     StrEq("mcp_json_rest_bridge_request_mcp_method_malformed")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_malformed"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":0})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32600,"message":"Missing MCP method field"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32600,"message":"Missing MCP method field"},"id":0,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, UnsupportedMethodReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"code":-32601,"message":"MCP method unsupported_method is not supported"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_not_supported",
    "method": "unsupported_method"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":0,"method":"unsupported_method"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32601,"message":"MCP method unsupported_method is not supported"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32601,"message":"MCP method unsupported_method is not supported"},"id":0,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, StatelessServerDiscoverReturnsLocalDiscoveryResponse) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"mcp-method", "server/discover"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"id":7,"jsonrpc":"2.0","result":{"_meta":{"io.modelcontextprotocol/serverInfo":{"name":"test-host","version":"1.0.0"}},"cacheScope":"public","capabilities":{"tools":{"listChanged":false}},"resultType":"complete","supportedVersions":["2024-11-05","2025-03-26","2025-06-18","2025-11-25","2026-07-28"],"ttlMs":0}})json"),
          _, _, StrEq("mcp_json_rest_bridge_filter_server_discover")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "server/discover",
    "params": {
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":7,"method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  response_headers_ = {{"content-type", "application/json"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body(
      R"json({"id":7,"jsonrpc":"2.0","result":{"_meta":{"io.modelcontextprotocol/serverInfo":{"name":"test-host","version":"1.0.0"}},"cacheScope":"public","capabilities":{"tools":{"listChanged":false}},"resultType":"complete","supportedVersions":["2024-11-05","2025-03-26","2025-06-18","2025-11-25","2026-07-28"],"ttlMs":0}})json");
  const std::string unmodified_response_body = response_body.toString();
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_body.toString(), StrEq(unmodified_response_body));
}

TEST_F(McpJsonRestBridgeFilterTest, NonStatelessServerDiscoverFallsBackToUnsupportedMethod) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"code":-32601,"message":"MCP method server/discover is not supported"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_not_supported",
    "method": "server/discover"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":7,"method":"server/discover"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

class ServerDiscoverCacheConfigTest : public McpJsonRestBridgeFilterTest {
protected:
  void runDiscoverAndExpectCache(absl::string_view expected_cache_scope, uint64_t expected_ttl_ms) {
    proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
        "2026-07-28");
    ASSERT_OK(makeFilter());

    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "test-host"},
                        {"mcp-method", "server/discover"},
                        {"mcp-protocol-version", "2026-07-28"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);

    std::string local_reply_body;
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Eq(Http::Code::OK), _, _, _,
                               StrEq("mcp_json_rest_bridge_filter_server_discover")))
        .WillOnce(testing::SaveArg<1>(&local_reply_body));

    Buffer::OwnedImpl body(
        R"json({"jsonrpc":"2.0","id":7,"method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer);

    const auto result = nlohmann::json::parse(local_reply_body)["result"];
    EXPECT_EQ(result["cacheScope"].get<std::string>(), expected_cache_scope);
    EXPECT_EQ(result["ttlMs"], expected_ttl_ms);
  }
};

TEST_F(ServerDiscoverCacheConfigTest, UnspecifiedCacheScopeDefaultsToPublic) {
  proto_config_.mutable_server_info()->mutable_server_discovery_cache_config();
  runDiscoverAndExpectCache("public", 0);
}

TEST_F(ServerDiscoverCacheConfigTest, ConfiguredPublicCacheScope) {
  auto* cache_config = proto_config_.mutable_server_info()->mutable_server_discovery_cache_config();
  cache_config->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PUBLIC);
  cache_config->mutable_ttl()->set_seconds(60);
  runDiscoverAndExpectCache("public", 60000);
}

TEST_F(ServerDiscoverCacheConfigTest, ConfiguredPrivateCacheScope) {
  auto* cache_config = proto_config_.mutable_server_info()->mutable_server_discovery_cache_config();
  cache_config->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  // Sub-second precision is converted to milliseconds.
  cache_config->mutable_ttl()->set_seconds(1);
  cache_config->mutable_ttl()->set_nanos(500000000);
  runDiscoverAndExpectCache("private", 1500);
}

TEST_F(McpJsonRestBridgeFilterTest, StatelessInitializeIsRejectedAsUnsupportedMethod) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"mcp-method", "initialize"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::NotFound),
          StrEq(R"json({"code":-32601,"message":"MCP method initialize is not supported"})json"), _,
          _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_not_supported",
    "method": "initialize",
    "params": {
      "protocolVersion": "2026-07-28",
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2026-07-28","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessNotificationsInitializedIsRejectedAsUnsupportedMethod) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"mcp-method", "notifications/initialized"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::NotFound),
          StrEq(
              R"json({"code":-32601,"message":"MCP method notifications/initialized is not supported"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_not_supported",
    "method": "notifications/initialized",
    "params": {
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","method":"notifications/initialized","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32601,"message":"MCP method notifications/initialized is not supported"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32601,"message":"MCP method notifications/initialized is not supported"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, LegacyInitializeStillServedWhenStatelessProtocolSupported) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"id":0,"jsonrpc":"2.0","result":{"capabilities":{"tools":{"listChanged":false}},"protocolVersion":"2025-06-18","serverInfo":{"name":"test-host","version":"1.0.0"}}})json"),
          _, _, StrEq("mcp_json_rest_bridge_filter_initialize")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "initialize",
    "params": {
      "protocolVersion": "2025-06-18"
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       LegacyNotificationsInitializedStillServedWhenStatelessProtocolSupported) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::Accepted), StrEq(""), _, _,
                             StrEq("mcp_json_rest_bridge_filter_initialize_ack")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "notifications/initialized"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, NonStringMethodReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(
                  Eq(Http::Code::OK),
                  StrEq(R"json({"code":-32600,"message":"MCP method field is not a string"})json"),
                  _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_malformed")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_method_malformed"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":0,"method":123})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32600,"message":"MCP method field is not a string"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32600,"message":"MCP method field is not a string"},"id":0,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, MissingIdFieldReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32600,"message":"Missing ID field"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_id_not_found")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_id_not_found",
    "method": "tools/list"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32600,"message":"Missing ID field"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32600,"message":"Missing ID field"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, IdFieldWithNonNumericStringIsAccepted) {
  ASSERT_OK(makeFilter());

  // Now that string IDs are valid, a non-numeric string ID should pass validation.
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":"string_id","method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"tools":[{"name":"google.api.CreateApiKey"}]})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":"string_id","result":{"tools":[{"name":"google.api.CreateApiKey"}]}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, IdFieldWithFloatReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32600,"message":"Missing ID field"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_id_not_found")));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123.45,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32600,"message":"Missing ID field"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32600,"message":"Missing ID field"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, UnsupportedNotificationReturnsBadRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // A notification without an ID is rejected as an unsupported method rather than for the missing
  // ID, and with an HTTP error status since it has no JSON-RPC response.
  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32601,"message":"MCP method notifications/cancelled is not supported"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, NotificationsInitializedWithIdReturnsUnsupportedMethodError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // With an ID, the message is a request rather than a notification, so it does not get an empty
  // 202 Accepted response.
  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"code":-32601,"message":"MCP method notifications/initialized is not supported"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_method_not_supported")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, NotificationsInitializedWithNullIdReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // A message with an "id" member, even a null one, is not a notification, so its ID is validated.
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32600,"message":"Missing ID field"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_id_not_found")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":null,"method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, InvalidInputJsonReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"JSON parse error"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_failed_to_parse_json_rpc")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_failed_to_parse_json_rpc"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123)json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32700,"message":"JSON parse error"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32700,"message":"JSON parse error"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, HeadersOnlyPostRequestReturnsParseError) {
  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"JSON parse error"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_failed_to_parse_json_rpc")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_failed_to_parse_json_rpc"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::StopIteration);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32700,"message":"JSON parse error"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32700,"message":"JSON parse error"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, EmptyRequestBodyReturnsParseError) {
  ASSERT_OK(makeFilter());

  // The body is still expected, so decodeHeaders() must not reply yet.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // This newer expectation takes precedence over the one above.
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"JSON parse error"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_failed_to_parse_json_rpc")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_failed_to_parse_json_rpc"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body;
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, InvalidProtocolVersionParamsReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"code":-32602,"message":"Missing valid protocolVersion in initialize request"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_initialize_not_valid")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_initialize_not_valid",
    "method": "initialize",
    "params": {
      "protocolVersion": 123
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":123}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32602,"message":"Missing valid protocolVersion in initialize request"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Missing valid protocolVersion in initialize request"},"id":0,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallRedirectUrlAndBodyToBackendResponseRewriteToJsonRpc) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  request_headers_.setContentLength(request_body.toString().size());

  testing::InSequence s;
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Protobuf::Struct expected_request_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "parent": "projects/test-codelab",
        "key": {
          "displayName": "display-key"
        }
      }
    }
  })json",
                            expected_request_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_request_metadata)));

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "parent": "projects/test-codelab",
        "key": {
          "displayName": "display-key"
        }
      }
    },
    "backend_response_code": 200
  })json",
                            expected_response_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test-codelab/apiKeys"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
  EXPECT_THAT(request_headers_.getContentLengthValue(),
              StrEq(std::to_string(request_body.toString().size())));
  EXPECT_THAT(request_headers_.getContentTypeValue(), StrEq("application/json"));
  ASSERT_THAT(request_headers_.get(Http::CustomHeaders::get().AcceptEncoding), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::CustomHeaders::get().AcceptEncoding)[0]->value().getStringView(),
      StrEq("identity"));
  EXPECT_EQ(nlohmann::json::parse(request_body.toString()),
            nlohmann::json::parse(R"json({"displayName":"display-key"})json"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"displayName":"display-key","createTime":"1970-01-01T00:00:22Z"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":123,"result":{"content":[{"text":"{\"displayName\":\"display-key\",\"createTime\":\"1970-01-01T00:00:22Z\"}","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallStatelessResponseIncludesResultType) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "create_api_key"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"accept", "application/json, text/event-stream"}};

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");

  request_headers_.setContentLength(request_body.toString().size());

  testing::InSequence s;

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Protobuf::Struct expected_request_metadata;
  MessageUtil::loadFromJson(R"json(
  {
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "parent": "projects/test-codelab",
        "key": {
          "displayName": "display-key"
        }
      },
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}
      }
    }
  })json",
                            expected_request_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_request_metadata)));

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json(
  {
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "parent": "projects/test-codelab",
        "key": {
          "displayName": "display-key"
        }
      },
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}
      }
    },
    "backend_response_code": 200
  })json",
                            expected_response_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test-codelab/apiKeys"));

  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  EXPECT_THAT(request_headers_.getContentLengthValue(),
              StrEq(std::to_string(request_body.toString().size())));

  EXPECT_THAT(request_headers_.getContentTypeValue(), StrEq("application/json"));

  ASSERT_THAT(request_headers_.get(Http::CustomHeaders::get().AcceptEncoding), SizeIs(1));

  EXPECT_THAT(
      request_headers_.get(Http::CustomHeaders::get().AcceptEncoding)[0]->value().getStringView(),
      StrEq("identity"));

  EXPECT_EQ(nlohmann::json::parse(request_body.toString()),
            nlohmann::json::parse(R"json({"displayName":"display-key"})json"));

  response_headers_ = {
      {"content-type", "application/json"},
      {"content-length", "123456"},
      {":status", "200"},
  };

  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl response_body(
      R"json({"displayName":"display-key","createTime":"1970-01-01T00:00:22Z"})json");

  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));

  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":123,"result":{"content":[{"text":"{\"displayName\":\"display-key\",\"createTime\":\"1970-01-01T00:00:22Z\"}","type":"text"}],"isError":false,"resultType":"complete"}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListStatelessResponsePassesThroughResultType) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/list"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));

  response_headers_ = {
      {"content-type", "application/json"},
      {"content-length", "123456"},
      {":status", "200"},
  };

  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl response_body(
      R"json({"resultType":"complete","tools":[{"name":"google.api.CreateApiKey"}]})json");

  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));

  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":123,"result":{"resultType":"complete","tools":[{"name":"google.api.CreateApiKey"}]}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListStatelessMatchingMcpMethodHeaderProcessesRequest) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/list"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListStatelessMissingMcpMethodHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListStatelessMismatchedMcpMethodHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListStatelessDuplicateMcpMethodHeadersReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/list"},
                      {"mcp-method", "tools/list"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallStatelessMatchingMcpNameHeaderProcessesRequest) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "list_api_keys"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallStatelessMissingMcpNameHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessMismatchedMcpNameHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "get_api_key"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallStatelessMissingParamsNameReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "list_api_keys"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_mcp_header_mismatch",
    "method": "tools/call",
    "params": {
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessDuplicateMcpNameHeadersReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "list_api_keys"},
                      {"mcp-name", "list_api_keys"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallStatelessBase64EncodedMcpNameHeaderProcessesRequest) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      // spellchecker:off
                      {"mcp-name", "=?base64?bGlzdF9hcGlfa2V5cw==?="},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  // spellchecker:off
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessMalformedBase64McpNameHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "=?base64?%%%%?="},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessBase64McpNameMissingOnePaddingCharReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "=?base64?bGlzdF9hcGlfa2V5cw=?="},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessBase64McpNameMissingAllPaddingReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "=?base64?bGlzdF9hcGlfa2V5cw?="},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessUnterminatedBase64McpNameHeaderReturnsHeaderMismatch) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());
  // spellchecker:off
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      // spellchecker:off
                      {"mcp-name", "=?base64?bGlzdF9hcGlfa2V5cw=="},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  // spellchecker:off
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  std::string local_reply_body;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr(R"json("code":-32020)json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")))
      .WillOnce([&local_reply_body](Http::Code, absl::string_view body,
                                    std::function<void(Http::ResponseHeaderMap&)>,
                                    const std::optional<Grpc::Status::GrpcStatus>,
                                    absl::string_view) { local_reply_body = std::string(body); });

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));

  ASSERT_FALSE(local_reply_body.empty());
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(local_reply_body);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  const nlohmann::json json_rpc_error = nlohmann::json::parse(response_body.toString());
  EXPECT_EQ(json_rpc_error["jsonrpc"], "2.0");
  EXPECT_EQ(json_rpc_error["id"], 123);
  EXPECT_EQ(json_rpc_error["error"]["code"], -32020);
}

constexpr char kEmptyBase64Payload[] = "=?base64?"
                                       "?=";

enum class McpNameHeaderOutcome { Forwarded, HeaderMismatch, UnknownTool };

struct McpNameHeaderDecodingCase {
  std::string test_name;
  std::string mcp_name_header;
  std::string body_tool_name;
  McpNameHeaderOutcome outcome;
  std::string expected_path;
};

class McpNameHeaderDecodingTest : public McpJsonRestBridgeFilterTest,
                                  public testing::WithParamInterface<McpNameHeaderDecodingCase> {};

INSTANTIATE_TEST_SUITE_P(
    McpNameHeaderDecoding, McpNameHeaderDecodingTest,
    testing::Values(
        McpNameHeaderDecodingCase{"PlainLiteral", "list_api_keys", "list_api_keys",
                                  McpNameHeaderOutcome::Forwarded,
                                  "/v1/projects/test-codelab/apiKeys"},
        McpNameHeaderDecodingCase{"ValidBase64", "=?base64?bGlzdF9hcGlfa2V5cw==?=", "list_api_keys",
                                  McpNameHeaderOutcome::Forwarded,
                                  "/v1/projects/test-codelab/apiKeys"},
        McpNameHeaderDecodingCase{"PrefixWithoutSuffixIsLiteral", "=?base64?SGVsbG8=",
                                  "=?base64?SGVsbG8=", McpNameHeaderOutcome::Forwarded,
                                  "/v1/projects/test-codelab/literal"},
        McpNameHeaderDecodingCase{"PrefixWithoutSuffixIsNotDecoded", "=?base64?SGVsbG8=", "Hello",
                                  McpNameHeaderOutcome::HeaderMismatch, ""},
        // The empty name passes header validation and then fails the tool lookup.
        McpNameHeaderDecodingCase{"EmptyBase64PayloadDecodesToEmptyString", kEmptyBase64Payload, "",
                                  McpNameHeaderOutcome::UnknownTool, ""},
        McpNameHeaderDecodingCase{"EmptyBase64PayloadMismatchesNonEmptyName", kEmptyBase64Payload,
                                  "list_api_keys", McpNameHeaderOutcome::HeaderMismatch, ""},
        McpNameHeaderDecodingCase{"MalformedNonEmptyBase64IsRejected", "=?base64?%%%?=",
                                  "list_api_keys", McpNameHeaderOutcome::HeaderMismatch, ""}),
    [](const testing::TestParamInfo<McpNameHeaderDecodingCase>& info) {
      return info.param.test_name;
    });

TEST_P(McpNameHeaderDecodingTest, ValidatesDecodedMcpNameHeader) {
  const McpNameHeaderDecodingCase& test_case = GetParam();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  auto* literal_tool = proto_config_.mutable_tool_config()->add_tools();
  literal_tool->set_name("=?base64?SGVsbG8=");
  literal_tool->mutable_http_rule()->set_get("/v1/{parent=projects/*}/literal");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", test_case.mcp_name_header},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  switch (test_case.outcome) {
  case McpNameHeaderOutcome::Forwarded:
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
    break;
  case McpNameHeaderOutcome::HeaderMismatch:
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Eq(Http::Code::BadRequest),
                               testing::HasSubstr(R"json("code":-32020)json"), _, _,
                               StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));
    break;
  case McpNameHeaderOutcome::UnknownTool:
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Eq(Http::Code::OK),
                               StrEq(R"json({"code":-32602,"message":"Unknown tool"})json"), _, _,
                               StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_unknown")));
    break;
  }

  const nlohmann::json request = {
      {"jsonrpc", "2.0"},
      {"id", 123},
      {"method", "tools/call"},
      {"params",
       {{"name", test_case.body_tool_name},
        {"arguments", {{"parent", "projects/test-codelab"}}},
        {"_meta",
         {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
          {"io.modelcontextprotocol/clientCapabilities", nlohmann::json::object()}}}}}};
  Buffer::OwnedImpl request_body(request.dump());

  if (test_case.outcome == McpNameHeaderOutcome::Forwarded) {
    EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
              Http::FilterDataStatus::Continue);
    EXPECT_THAT(request_headers_.getPathValue(), StrEq(test_case.expected_path));
    EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  } else {
    EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer);
    EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  }
}

// Tests for the validation of configured Mcp-Param-{name} headers.
class McpParamHeaderTest : public McpJsonRestBridgeFilterTest {
public:
  void SetUp() override {
    McpJsonRestBridgeFilterTest::SetUp();
    proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
        "2026-07-28");
    TestUtility::loadFromYaml(R"yaml(
name: param_tool
http_rule:
  post: "/v1/params"
  body: "*"
mcp_param_headers:
  - name: Region
    property_path: ["region"]
    type: STRING
  - name: Count
    property_path: ["count"]
    type: INTEGER
  - name: Dry-Run
    property_path: ["dry_run"]
    type: BOOLEAN
  - name: Dotted
    property_path: ["user.region"]
    type: STRING
  - name: Nested
    property_path: ["user", "region"]
    type: STRING
)yaml",
                              *proto_config_.mutable_tool_config()->add_tools());
  }

  void decodeToolsCallHeaders(absl::string_view tool_name,
                              const std::vector<std::pair<std::string, std::string>>& extra_headers,
                              bool stateless = true) {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {"mcp-method", "tools/call"},
                        {"mcp-name", std::string(tool_name)},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    if (stateless) {
      request_headers_.addCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
    }
    for (const auto& [name, value] : extra_headers) {
      request_headers_.addCopy(Http::LowerCaseString(name), value);
    }
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
  }

  static std::string toolsCallBody(absl::string_view tool_name, const nlohmann::json& arguments,
                                   bool stateless = true) {
    nlohmann::json params = {{"name", std::string(tool_name)}, {"arguments", arguments}};
    if (stateless) {
      params["_meta"] = {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                         {"io.modelcontextprotocol/clientCapabilities", nlohmann::json::object()}};
    }
    return nlohmann::json{
        {"jsonrpc", "2.0"}, {"id", 123}, {"method", "tools/call"}, {"params", params}}
        .dump();
  }

  void expectHeaderMismatch(absl::string_view header_name) {
    EXPECT_CALL(
        decoder_callbacks_,
        sendLocalReply(
            Eq(Http::Code::BadRequest),
            testing::AllOf(testing::HasSubstr(R"json("code":-32020)json"),
                           testing::HasSubstr(absl::StrCat(
                               header_name, " header does not match the request body arguments"))),
            _, _, StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));
  }
};

struct McpParamHeaderCase {
  std::string test_name;
  std::string arguments;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string mismatched_header;
};

void PrintTo(const McpParamHeaderCase& test_case, std::ostream* os) { *os << test_case.test_name; }

class McpParamHeaderValidationTest : public McpParamHeaderTest,
                                     public testing::WithParamInterface<McpParamHeaderCase> {};

INSTANTIATE_TEST_SUITE_P(
    McpParamHeaderValidation, McpParamHeaderValidationTest,
    testing::ValuesIn(std::vector<McpParamHeaderCase>{
        // Presence.
        {"BothAbsent", R"({})", {}, ""},
        {"ArgumentNullAndHeaderAbsent", R"({"region":null})", {}, ""},
        {"ArgumentPresentAndHeaderMissing", R"({"region":"us-west1"})", {}, "mcp-param-region"},
        {"HeaderPresentAndArgumentMissing",
         R"({})",
         {{"mcp-param-region", "us-west1"}},
         "mcp-param-region"},
        {"HeaderPresentAndArgumentNull",
         R"({"region":null})",
         {{"mcp-param-region", "null"}},
         "mcp-param-region"},
        {"DuplicateHeaderAndArgumentPresent",
         R"({"region":"us-west1"})",
         {{"mcp-param-region", "us-west1"}, {"mcp-param-region", "us-west1"}},
         "mcp-param-region"},
        {"DuplicateHeaderAndArgumentMissing",
         R"({})",
         {{"mcp-param-region", "us-west1"}, {"mcp-param-region", "us-west1"}},
         "mcp-param-region"},
        // STRING.
        {"StringMatches", R"({"region":"us-west1"})", {{"mcp-param-region", "us-west1"}}, ""},
        {"HeaderNameIsCaseInsensitive",
         R"({"region":"us-west1"})",
         {{"MCP-PARAM-REGION", "us-west1"}},
         ""},
        {"StringMismatch",
         R"({"region":"us-west1"})",
         {{"mcp-param-region", "us-east1"}},
         "mcp-param-region"},
        {"StringIsCaseSensitive",
         R"({"region":"us-west1"})",
         {{"mcp-param-region", "US-WEST1"}},
         "mcp-param-region"},
        {"StringWithInteriorSpaceAndTabMatches",
         R"({"region":"us west\t1"})",
         {{"mcp-param-region", "us west\t1"}},
         ""},
        {"Base64NonAsciiStringMatches",
         R"({"region":"Hello, \u4e16\u754c"})",
         {{"mcp-param-region", "=?base64?SGVsbG8sIOS4lueVjA==?="}},
         ""},
        {"Base64ControlCharacterStringMatches",
         R"({"region":"line1\nline2"})",
         {{"mcp-param-region", "=?base64?bGluZTEKbGluZTI=?="}},
         ""},
        {"Base64StringMismatch",
         R"({"region":"Hello"})",
         {{"mcp-param-region", "=?base64?SGVsbG8sIOS4lueVjA==?="}},
         "mcp-param-region"},
        {"MalformedBase64IsRejected",
         R"({"region":"us-west1"})",
         {{"mcp-param-region", "=?base64?%%%?="}},
         "mcp-param-region"},
        {"StringArgumentMustBeAString",
         R"({"region":42})",
         {{"mcp-param-region", "42"}},
         "mcp-param-region"},
        // Raw header characters.
        {"RawNonAsciiValueIsRejected",
         R"({"region":"caf\u00e9"})",
         {{"mcp-param-region", "caf\xc3\xa9"}},
         "mcp-param-region"},
        {"RawDeleteCharacterIsRejected",
         R"({"region":"us\u007fwest1"})",
         {{"mcp-param-region", "us\x7f"
                               "west1"}},
         "mcp-param-region"},
        {"RawControlCharacterIsRejected",
         R"({"region":"us\u0001west1"})",
         {{"mcp-param-region", "us\x01"
                               "west1"}},
         "mcp-param-region"},
        // BOOLEAN.
        {"BooleanTrueMatches", R"({"dry_run":true})", {{"mcp-param-dry-run", "true"}}, ""},
        {"BooleanFalseMatches", R"({"dry_run":false})", {{"mcp-param-dry-run", "false"}}, ""},
        {"BooleanMismatch",
         R"({"dry_run":true})",
         {{"mcp-param-dry-run", "false"}},
         "mcp-param-dry-run"},
        {"BooleanHeaderIsCaseSensitive",
         R"({"dry_run":true})",
         {{"mcp-param-dry-run", "True"}},
         "mcp-param-dry-run"},
        {"BooleanHeaderMustBeTrueOrFalse",
         R"({"dry_run":true})",
         {{"mcp-param-dry-run", "1"}},
         "mcp-param-dry-run"},
        {"BooleanArgumentMustBeABoolean",
         R"({"dry_run":"true"})",
         {{"mcp-param-dry-run", "true"}},
         "mcp-param-dry-run"},
        // INTEGER.
        {"IntegerMatches", R"({"count":42})", {{"mcp-param-count", "42"}}, ""},
        {"NegativeIntegerMatches", R"({"count":-7})", {{"mcp-param-count", "-7"}}, ""},
        {"IntegralFloatArgumentMatchesInteger",
         R"({"count":42.0})",
         {{"mcp-param-count", "42"}},
         ""},
        {"IntegerArgumentMatchesIntegralDecimalHeader",
         R"({"count":42})",
         {{"mcp-param-count", "42.0"}},
         ""},
        {"MaxSafeIntegerMatches",
         R"({"count":9007199254740991})",
         {{"mcp-param-count", "9007199254740991"}},
         ""},
        {"MinSafeIntegerMatches",
         R"({"count":-9007199254740991})",
         {{"mcp-param-count", "-9007199254740991"}},
         ""},
        {"IntegerMismatch", R"({"count":42})", {{"mcp-param-count", "43"}}, "mcp-param-count"},
        {"NonIntegralArgumentIsRejected",
         R"({"count":42.5})",
         {{"mcp-param-count", "42.5"}},
         "mcp-param-count"},
        {"NonIntegralHeaderIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "42.5"}},
         "mcp-param-count"},
        // Exact parsing: as doubles, these header values would round to the integral argument.
        {"NonIntegralHeaderNearSafeRangeLimitIsRejected",
         R"({"count":9007199254740990})",
         {{"mcp-param-count", "9007199254740990.5"}},
         "mcp-param-count"},
        {"HeaderWithTinyFractionIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "42.00000000000000001"}},
         "mcp-param-count"},
        {"MaxSafeIntegerWithZeroFractionMatches",
         R"({"count":9007199254740991})",
         {{"mcp-param-count", "9007199254740991.000"}},
         ""},
        {"HeaderWithEmptyFractionIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "42."}},
         "mcp-param-count"},
        {"HeaderWithPlusSignIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "+42"}},
         "mcp-param-count"},
        {"HeaderWithExponentIsRejected",
         R"({"count":1000})",
         {{"mcp-param-count", "1e3"}},
         "mcp-param-count"},
        {"HeaderWithoutDigitsIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "-"}},
         "mcp-param-count"},
        {"EmptyHeaderDoesNotMatchZero",
         R"({"count":0})",
         {{"mcp-param-count", ""}},
         "mcp-param-count"},
        {"InfiniteHeaderIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "inf"}},
         "mcp-param-count"},
        {"NanHeaderIsRejected", R"({"count":0})", {{"mcp-param-count", "nan"}}, "mcp-param-count"},
        {"HexadecimalHeaderIsRejected",
         R"({"count":26})",
         {{"mcp-param-count", "0x1a"}},
         "mcp-param-count"},
        // " 42 ", which Base64 can carry even though plain header values are trimmed.
        {"Base64IntegerHeaderWithSpacesIsRejected",
         R"({"count":42})",
         {{"mcp-param-count", "=?base64?IDQyIA==?="}},
         "mcp-param-count"},
        {"ArgumentAboveSafeRangeIsRejected",
         R"({"count":9007199254740992})",
         {{"mcp-param-count", "9007199254740992"}},
         "mcp-param-count"},
        {"ArgumentBelowSafeRangeIsRejected",
         R"({"count":-9007199254740992})",
         {{"mcp-param-count", "-9007199254740992"}},
         "mcp-param-count"},
        // 2^64 - 1 only fits in an unsigned 64-bit integer. Read as signed, it would be -1.
        {"UnsignedArgumentAboveInt64RangeIsRejected",
         R"({"count":18446744073709551615})",
         {{"mcp-param-count", "-1"}},
         "mcp-param-count"},
        {"FloatArgumentAboveSafeRangeIsRejected",
         R"({"count":9007199254740992.0})",
         {{"mcp-param-count", "9007199254740992"}},
         "mcp-param-count"},
        {"HeaderAboveSafeRangeIsRejected",
         R"({"count":9007199254740991})",
         {{"mcp-param-count", "9007199254740992"}},
         "mcp-param-count"},
        {"IntegerArgumentMustBeANumber",
         R"({"count":"42"})",
         {{"mcp-param-count", "42"}},
         "mcp-param-count"},
        {"Base64IntegerHeaderMatches",
         R"({"count":42})",
         {{"mcp-param-count", "=?base64?NDI=?="}},
         ""},
        // Literal property paths.
        {"DottedLiteralKeyMatches", R"({"user.region":"eu"})", {{"mcp-param-dotted", "eu"}}, ""},
        {"DottedLiteralKeyIsNotSplit",
         R"({"user":{"region":"eu"}})",
         {{"mcp-param-dotted", "eu"}, {"mcp-param-nested", "eu"}},
         "mcp-param-dotted"},
        {"NestedPathMatches", R"({"user":{"region":"eu"}})", {{"mcp-param-nested", "eu"}}, ""},
        {"NestedPathDoesNotMatchDottedKey",
         R"({"user.region":"eu"})",
         {{"mcp-param-dotted", "eu"}, {"mcp-param-nested", "eu"}},
         "mcp-param-nested"},
        {"NestedPathWithMissingLeafIsAbsent", R"({"user":{}})", {}, ""},
        {"NestedPathThroughNonObjectIsAbsent", R"({"user":"eu"})", {}, ""},
        {"HeaderForNestedPathThroughNonObjectIsRejected",
         R"({"user":"eu"})",
         {{"mcp-param-nested", "eu"}},
         "mcp-param-nested"},
        {"HeaderForNestedPathThroughNullIsRejected",
         R"({"user":null})",
         {{"mcp-param-nested", "eu"}},
         "mcp-param-nested"},
        // Multiple mappings.
        {"MultipleMappingsAllMatch",
         R"({"region":"us-west1","count":3,"dry_run":false,"user":{"region":"eu"}})",
         {{"mcp-param-region", "us-west1"},
          {"mcp-param-count", "3"},
          {"mcp-param-dry-run", "false"},
          {"mcp-param-nested", "eu"}},
         ""},
        {"MultipleMappingsWithOneMismatch",
         R"({"region":"us-west1","count":3,"dry_run":false,"user":{"region":"eu"}})",
         {{"mcp-param-region", "us-west1"},
          {"mcp-param-count", "4"},
          {"mcp-param-dry-run", "false"},
          {"mcp-param-nested", "eu"}},
         "mcp-param-count"},
    }),
    [](const testing::TestParamInfo<McpParamHeaderCase>& info) { return info.param.test_name; });

TEST_P(McpParamHeaderValidationTest, ValidatesConfiguredHeaders) {
  const McpParamHeaderCase& test_case = GetParam();
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", test_case.headers);
  Buffer::OwnedImpl body(toolsCallBody("param_tool", nlohmann::json::parse(test_case.arguments)));

  if (test_case.mismatched_header.empty()) {
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
    EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/params"));
    EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
  } else {
    expectHeaderMismatch(test_case.mismatched_header);
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer);
    EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  }
}

TEST_F(McpParamHeaderTest, MissingArgumentsFieldWithHeaderIsRejected) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", {{"mcp-param-region", "us-west1"}});

  expectHeaderMismatch("mcp-param-region");
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"param_tool","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpParamHeaderTest, ValidatedHeaderIsForwardedUnchanged) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", {{"mcp-param-region", "=?base64?dXMtd2VzdDE=?="}});

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Buffer::OwnedImpl body(toolsCallBody("param_tool", {{"region", "us-west1"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(request_headers_.get_("mcp-param-region"), "=?base64?dXMtd2VzdDE=?=");
}

TEST_F(McpParamHeaderTest, LegacyRequestSkipsValidation) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", {{"mcp-param-region", "us-east1"}}, /*stateless=*/false);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Buffer::OwnedImpl body(
      toolsCallBody("param_tool", {{"region", "us-west1"}, {"count", 1}}, /*stateless=*/false));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/params"));
}

TEST_F(McpParamHeaderTest, ToolWithoutMappingsIgnoresParamHeaders) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("list_api_keys", {{"mcp-param-region", "us-east1"}});

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Buffer::OwnedImpl body(toolsCallBody(
      "list_api_keys", {{"parent", "projects/test-codelab"}, {"region", "us-west1"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?region=us-west1"));
}

TEST_F(McpParamHeaderTest, UnconfiguredParamHeaderIsIgnored) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", {{"mcp-param-other", "value"}});

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Buffer::OwnedImpl body(toolsCallBody("param_tool", {{"other", "different"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
}

TEST_F(McpParamHeaderTest, ToolsListIgnoresParamHeaders) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/list"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"mcp-param-region", "us-west1"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
}

TEST_F(McpParamHeaderTest, UnknownToolKeepsUnknownToolError) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("unknown_tool", {{"mcp-param-region", "us-west1"}});

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Unknown tool"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_unknown")));
  Buffer::OwnedImpl body(toolsCallBody("unknown_tool", {{"region", "us-east1"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpParamHeaderTest, MalformedArgumentsKeepMalformedArgumentsError) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("param_tool", {{"mcp-param-region", "us-west1"}});

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(
                  Eq(Http::Code::OK),
                  StrEq(R"json({"code":-32602,"message":"Tool arguments must be an object"})json"),
                  _, _, StrEq("mcp_json_rest_bridge_request_tools_call_arguments_malformed")));
  Buffer::OwnedImpl body(toolsCallBody("param_tool", "us-west1"));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpParamHeaderTest, MismatchedMcpNameKeepsMcpNameError) {
  ASSERT_OK(makeFilter());
  decodeToolsCallHeaders("list_api_keys", {{"mcp-param-region", "us-east1"}});

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             testing::HasSubstr("Mcp-Name header does not match"), _, _,
                             StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));
  Buffer::OwnedImpl body(toolsCallBody("param_tool", {{"region", "us-west1"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpParamHeaderTest, PerRouteConfigMappingsAreValidated) {
  ASSERT_OK(makeFilter());
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: route_tool
        http_rule:
          get: "/v1/route"
        mcp_param_headers:
          - name: Zone
            property_path: ["zone"]
            type: STRING
)yaml",
                            per_route_proto);
  ASSERT_OK_AND_ASSIGN(auto per_route_config,
                       McpJsonRestBridgePerRouteConfig::create(per_route_proto));
  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(Return(per_route_config.get()));
  decodeToolsCallHeaders("route_tool", {{"mcp-param-zone", "b"}});

  expectHeaderMismatch("mcp-param-zone");
  Buffer::OwnedImpl body(toolsCallBody("route_tool", {{"zone", "a"}}));
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpParamHeaderTest, ConfigWithoutToolReturnsNoMappings) {
  ASSERT_OK(makeFilter());
  EXPECT_THAT(config_->mcpParamHeaders("param_tool", "", "/mcp"), SizeIs(5));
  EXPECT_THAT(config_->mcpParamHeaders("unknown_tool", "", "/mcp"), SizeIs(0));

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  ASSERT_OK_AND_ASSIGN(auto per_route_config,
                       McpJsonRestBridgePerRouteConfig::create(per_route_proto));
  EXPECT_THAT(per_route_config->mcpParamHeaders("param_tool", "", "/mcp"), SizeIs(0));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallLegacyProtocolVersionWithoutMcpHeadersProcessesRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "2025-11-25"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallMaxVersionWithoutStatelessMetaSkipsHeaderValidation) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsCallStatelessMetaWithLegacyMaxVersionSkipsHeaderValidation) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithoutHttpRuleBody) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  EXPECT_THAT(request_headers_.getContentLengthValue(), StrEq("0"));

  EXPECT_TRUE(request_body.toString().empty());
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithEscapedQueryParamKey) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","page size":1}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?page%20size=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  EXPECT_THAT(request_headers_.getContentLengthValue(), StrEq("0"));

  EXPECT_TRUE(request_body.toString().empty());
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithHeaderCookiesParams) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test","pageSize":1,"header":"header_value","cookie":"cookie_value","header_2":"header_2_value","cookie_2":"cookie_2_value"}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  EXPECT_THAT(request_headers_.getContentLengthValue(), StrEq("0"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("header")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header"))[0]->value().getStringView(),
              StrEq("header_value"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("header_2")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header_2"))[0]->value().getStringView(),
              StrEq("header_2_value"));
  ASSERT_THAT(request_headers_.get(Http::Headers::get().Cookie), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::Headers::get().Cookie)[0]->value().getStringView(),
              StrEq("cookie=cookie_value; cookie_2=cookie_2_value"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithHeaderOnlyParams) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  // Only header arguments are present, no cookie arguments.
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test","header":"hval","header_2":"hval2"}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test/apiKeys"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("header")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header"))[0]->value().getStringView(),
              StrEq("hval"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("header_2")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header_2"))[0]->value().getStringView(),
              StrEq("hval2"));
  // No cookie arguments provided, so no Cookie header should be set.
  EXPECT_THAT(request_headers_.get(Http::Headers::get().Cookie), SizeIs(0));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithCookieOnlyParams) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  // Only cookie arguments are present, no header arguments.
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test","cookie":"cval","cookie_2":"cval2"}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test/apiKeys"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  // No header arguments provided, so no custom headers should be set.
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header")), SizeIs(0));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("header_2")), SizeIs(0));
  // Cookie header should be set.
  ASSERT_THAT(request_headers_.get(Http::Headers::get().Cookie), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::Headers::get().Cookie)[0]->value().getStringView(),
              StrEq("cookie=cval; cookie_2=cval2"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolNameNotFoundReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Tool name not found"})json"), _,
                             _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_missing")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_tool_name_missing",
    "method": "tools/call"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Tool name not found"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Tool name not found"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, InvalidToolNameReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Tool name not found"})json"), _,
                             _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_missing")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_tool_name_missing",
    "method": "tools/call",
    "params": {
      "name": {}
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  // The tool name is not a valid string type.
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":{}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Tool name not found"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Tool name not found"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, UnknownToolReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Unknown tool"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_unknown")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_tool_name_unknown",
    "method": "tools/call",
    "params": {
      "name": "unknown_tool",
      "arguments": {}
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"unknown_tool","arguments":{}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Unknown tool"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Unknown tool"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolParamsNotFoundReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Invalid params"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_missing")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_tool_name_missing",
    "method": "tools/call"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/call"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Invalid params"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Invalid params"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallMissingRequiredArgReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(R"json({"code":-32602,"message":"Could not find value for path: parent"})json"), _,
          _, StrEq("mcp_json_rest_bridge_request_tools_call_missing_required_arg")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_missing_required_arg",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "foo": "bar"
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"foo":"bar"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32602,"message":"Could not find value for path: parent"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Could not find value for path: parent"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallPathTraversalRejectedReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"code":-32602,"message":"path template variable 'parent' must not contain path traversal segments"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_tools_call_path_traversal_rejected")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_path_traversal_rejected",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": {
        "parent": "projects/../secrets",
        "key": {
          "displayName": "display-key"
        }
      }
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/../secrets","key":{"displayName":"display-key"}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32602,"message":"path template variable 'parent' must not contain path traversal segments"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"path template variable 'parent' must not contain path traversal segments"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallInvalidHttpRuleReturnsError) {
  proto_config_.Clear();
  TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
tool_config:
  tools:
    - name: empty_http_rule_tool
      http_rule: {}
)yaml",
                            proto_config_);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"HttpRule is malformed"})json"),
                             _, _,
                             StrEq("mcp_json_rest_bridge_internal_tools_call_invalid_http_rule")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_internal_tools_call_invalid_http_rule",
    "method": "tools/call",
    "params": {
      "name": "empty_http_rule_tool",
      "arguments": {}
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"empty_http_rule_tool","arguments":{}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"HttpRule is malformed"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"HttpRule is malformed"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolArgumentsMustBeObjectReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(
                  Eq(Http::Code::OK),
                  StrEq(R"json({"code":-32602,"message":"Tool arguments must be an object"})json"),
                  _, _, StrEq("mcp_json_rest_bridge_request_tools_call_arguments_malformed")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_tools_call_arguments_malformed",
    "method": "tools/call",
    "params": {
      "name": "create_api_key",
      "arguments": 123
    }
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":123}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32602,"message":"Tool arguments must be an object"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Tool arguments must be an object"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, OptionalToolArguments) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"get_api_key"}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/apiKeys"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
  EXPECT_THAT(request_headers_.getContentLengthValue(), StrEq("0"));

  EXPECT_TRUE(request_body.toString().empty());

  response_headers_ = {{":status", "200"}, {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"name":"projects/test/apiKeys/123"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"{\"name\":\"projects/test/apiKeys/123\"}","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, BackendErrorReturnsToolCallError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test-codelab",
          "key": {
            "displayName": "display-key"
          }
        }
      }
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test-codelab",
          "key": {
            "displayName": "display-key"
          }
        }
      },
      "backend_response_code": 500
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test-codelab/apiKeys"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
  EXPECT_EQ(nlohmann::json::parse(request_body.toString()),
            nlohmann::json::parse(R"json({"displayName":"display-key"})json"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "500"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body("Server error");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getStatusValue(), StrEq("200"));
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"Server error","type":"text"}],"isError":true}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, BackendUnauthorizedPreserves401Status) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"}};

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "401"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body("Unauthorized");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getStatusValue(), StrEq("401"));
}

TEST_F(McpJsonRestBridgeFilterTest, BackendForbiddenPreserves403Status) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"}};

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "403"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body("Forbidden");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getStatusValue(), StrEq("403"));
}

TEST_F(McpJsonRestBridgeFilterTest, RejectInvalidUtf8BackendResponse) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test-codelab",
          "key": {
            "displayName": "display-key"
          }
        }
      }
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_tools_call_invalid_utf8",
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test-codelab",
          "key": {
            "displayName": "display-key"
          }
        }
      },
      "backend_response_code": 200
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // "\xF1" is an invalid UTF-8 start byte.
  Buffer::OwnedImpl response_body("this-is-invalid-\xF1");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"Backend response returns an invalid UTF-8 payload.","type":"text"}],"isError":true}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolListRewritePathForRequestAndTranslateResponse) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // Assumes the request body is split into different parts.
  Buffer::OwnedImpl request_first_body(R"json({"jsonrpc":"2.0")json");
  EXPECT_EQ(filter_->decodeData(request_first_body, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl request_second_body(R"json(,"id":12,"method":"tools/list"})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list",
      "backend_response_code": 200
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_second_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"tools":[{"name":"google.api.CreateApiKey"}]})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":12,"result":{"tools":[{"name":"google.api.CreateApiKey"}]}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListNotConfiguredFallbackToPassThrough) {
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
  TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
tool_config:
  tools:
    - name: create_api_key
      http_rule:
        post: "/v1/{parent=projects/*}/apiKeys"
        body: key
)yaml",
                            proto_config);
  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json");

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_internal_tools_list_passthrough",
    "method": "tools/list"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("POST"));
}

TEST_F(McpJsonRestBridgeFilterTest, EncodeDataReturnsStopIterationNoBufferWhenNotEndOfStream) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");
  request_headers_.setContentLength(request_body.toString().size());

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {":status", "200"}, {"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl first_chunk("part1");
  EXPECT_EQ(filter_->encodeData(first_chunk, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_TRUE(first_chunk.toString().empty());
  Buffer::OwnedImpl second_chunk("part2");
  EXPECT_EQ(filter_->encodeData(second_chunk, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(second_chunk.length())));
  EXPECT_EQ(
      nlohmann::json::parse(second_chunk.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":123,"result":{"content":[{"text":"part1part2","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolListWithNumericStringId) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":"12","method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"tools":[{"name":"google.api.CreateApiKey"}]})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":"12","result":{"tools":[{"name":"google.api.CreateApiKey"}]}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ErrorToolListResponseReturnsServerError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/list",
      "backend_response_code": 500
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "500"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body("Some internal error");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32000,"message":"Server error"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, InvalidToolListResponseReturnsServerError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_failed_to_parse_json_rpc",
      "method": "tools/list",
      "backend_response_code": 200
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"foo")json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32000,"message":"Server error"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, InvalidResponseStatusCodeReturnsServerError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/list",
      "backend_response_code": 500
    })json",
                              expected_response_metadata);

    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "invalid"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body("");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32000,"message":"Server error"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, QueryParamsFromMcpPathIsIgnored) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp?foo=bar"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));

  response_headers_ = {
      {"content-type", "application/json"}, {"content-length", "123456"}, {":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"tools":[{"name":"google.api.CreateApiKey"}]})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":12,"result":{"tools":[{"name":"google.api.CreateApiKey"}]}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallWithTransferEncodingChunkedRemovesContentLength) {
  ASSERT_OK(makeFilter());

  // 1. Request Path
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"transfer-encoding", "chunked"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}}}})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test-codelab/apiKeys"));
  EXPECT_FALSE(request_headers_.has(Http::Headers::get().ContentLength));

  // 2. Response Path
  response_headers_ = {{"content-type", "application/json"},
                       {"content-length", "123456"},
                       {":status", "200"},
                       {"transfer-encoding", "chunked"}};

  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl response_body(R"json({"displayName":"display-key"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_FALSE(response_headers_.has(Http::Headers::get().ContentLength));
}

TEST_F(McpJsonRestBridgeFilterTest, ProtocolVersionFallsBackToLatestSupportedWhenNotSupported) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"id":0,"jsonrpc":"2.0","result":{"capabilities":{"tools":{"listChanged":false}},"protocolVersion":"2025-11-25","serverInfo":{"name":"test-host","version":"1.0.0"}}})json"),
          _, _, _));
  // Assumes the protocolVersion is not supported.
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"unsupported-version"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body("initialize response");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest,
       NotificationsInitializedUnsupportedProtocolVersionReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "unsupported-version"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::BadRequest),
                     StrEq(R"json({"code":-32602,"message":"Unsupported MCP version"})json"), _, _,
                     StrEq("mcp_json_rest_bridge_request_unsupported_mcp_version")));
  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");
  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_unsupported_mcp_version",
    "method": "notifications/initialized"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Unsupported MCP version"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Unsupported MCP version"},"id":null,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest,
       NotificationsInitializedSupportedProtocolVersionProcessRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "2025-11-25"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::Accepted), StrEq(""), _, _,
                             StrEq("mcp_json_rest_bridge_filter_initialize_ack")));
  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListUnsupportedProtocolVersionReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "unsupported-version"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::OK),
                     StrEq(R"json({"code":-32602,"message":"Unsupported MCP version"})json"), _, _,
                     StrEq("mcp_json_rest_bridge_request_unsupported_mcp_version")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_unsupported_mcp_version",
    "method": "tools/list"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Unsupported MCP version"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Unsupported MCP version"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListSupportedProtocolVersionProcessRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "2025-11-25"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");
  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/list"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));

  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/discovery/v1/service/foo.googleapis.com/mcptools"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallUnsupportedProtocolVersionReturnsError) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "unsupported-version"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::OK),
                     StrEq(R"json({"code":-32602,"message":"Unsupported MCP version"})json"), _, _,
                     StrEq("mcp_json_rest_bridge_request_unsupported_mcp_version")));
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32602,"message":"Unsupported MCP version"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(),
              StrEq(std::to_string(response_body.length())));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Unsupported MCP version"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallSupportedProtocolVersionProcessRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "2025-11-25"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"list_api_keys","arguments":{"parent":"projects/test-codelab","pageSize":1}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(),
              StrEq("/v1/projects/test-codelab/apiKeys?pageSize=1"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, InitializeRequestIgnoreProtocolVersionHeader) {
  ASSERT_OK(makeFilter());

  // The MCP version header is not checked for initialize request.
  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"},
                      {"mcp-protocol-version", "unsupported-version"},
                      {":authority", "test-host"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"id":0,"jsonrpc":"2.0","result":{"capabilities":{"tools":{"listChanged":false}},"protocolVersion":"2025-06-18","serverInfo":{"name":"test-host","version":"1.0.0"}}})json"),
          _, _, _));
  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulates how the router filter handles the local response.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body("initialize response");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, RequestBodyExceedsLimitReturnsError) {
  proto_config_.Clear();
  TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
max_request_body_size:
  value: 10
)yaml",
                            proto_config_);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Eq(Http::Code::PayloadTooLarge), _, _, _,
                                                 StrEq("mcp_json_rest_bridge_request_too_large")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_too_large"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  Buffer::OwnedImpl body("12345678901"); // 11 bytes
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, ResponseBodyExceedsLimitReturnsError) {
  proto_config_.Clear();
  TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
max_response_body_size:
  value: 10
tool_config:
  tools:
    - name: create_api_key
      http_rule:
        post: "/v1/{parent=projects/*}/apiKeys"
        body: key
)yaml",
                            proto_config_);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test","key":{"displayName":"display-key"}}}})json");
  request_headers_.setContentLength(request_body.toString().size());

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Protobuf::Struct expected_request_metadata;
  MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test",
          "key": {
            "displayName": "display-key"
          }
        }
      }
    })json",
                            expected_request_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_request_metadata)));

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_too_large",
      "backend_response_code": 200,
      "method": "tools/call",
      "params": {
        "name": "create_api_key",
        "arguments": {
          "parent": "projects/test",
          "key": {
            "displayName": "display-key"
          }
        }
      }
    })json",
                            expected_response_metadata);

  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  response_headers_ = {{":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::OK),
          StrEq(
              R"json({"error":{"code":-32000,"message":"Response body too large"},"id":123,"jsonrpc":"2.0"})json"),
          _, _, StrEq("mcp_json_rest_bridge_response_too_large")));
  Buffer::OwnedImpl body("12345678901"); // 11 bytes
  EXPECT_EQ(filter_->encodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallHeadersOnly204EmitsSyntheticSuccessResult) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      }
    })json",
                              expected_request_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      },
      "backend_response_code": 204
    })json",
                              expected_response_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  const std::string expected =
      R"json({"id":7,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":false}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "204"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallHeadersOnly5xxEmitsSyntheticErrorResult) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      }
    })json",
                              expected_request_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      },
      "backend_response_code": 503
    })json",
                              expected_response_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  const std::string expected =
      R"json({"id":8,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":true}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "503"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeFilterTest, ToolCallHeadersOnly401PreservesStatusAndSetsMetadata) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      }
    })json",
                              expected_request_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/call",
      "params": {
        "name": "get_api_key"
      },
      "backend_response_code": 401
    })json",
                              expected_response_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  const std::string expected =
      R"json({"id":10,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":true}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "401"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "401");
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListHeadersOnly204EmitsSyntheticServerError) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_failed_to_parse_json_rpc",
      "method": "tools/list",
      "backend_response_code": 204
    })json",
                              expected_response_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }
  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":9,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  const std::string expected =
      R"json({"error":{"code":-32000,"message":"Server error"},"id":9,"jsonrpc":"2.0"})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "204"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListHeadersOnly5xxEmitsSyntheticServerError) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  {
    testing::InSequence s;
    Protobuf::Struct expected_request_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_ok",
      "method": "tools/list"
    })json",
                              expected_request_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_request_metadata)));

    Protobuf::Struct expected_response_metadata;
    MessageUtil::loadFromJson(R"json({
      "status": "mcp_json_rest_bridge_response_http_status_error",
      "method": "tools/list",
      "backend_response_code": 503
    })json",
                              expected_response_metadata);
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_response_metadata)));
  }
  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":11,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  const std::string expected =
      R"json({"error":{"code":-32000,"message":"Server error"},"id":11,"jsonrpc":"2.0"})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "503"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeFilterTest, OperationFailedHeadersOnlyDoesNotOverwriteMetadata) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Protobuf::Struct expected_error_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_request_failed_to_parse_json_rpc"
  })json",
                            expected_error_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_error_metadata)));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Eq(Http::Code::BadRequest), _, _, _, _));

  Buffer::OwnedImpl bad_body("not-json");
  EXPECT_EQ(filter_->decodeData(bad_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // If encodeHeaders is invoked with end_stream=true after OperationFailed, it must pass through
  // untouched without overwriting metadata, rewriting headers, or injecting an empty body.
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, _)).Times(0);
  response_headers_ = {{":status", "400"}, {"content-type", "text/plain"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(response_headers_.getStatusValue(), "400");
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("text/plain"));
  EXPECT_EQ(response_headers_.ContentLength(), nullptr);
}

TEST_F(McpJsonRestBridgeFilterTest, DynamicMetadataNotStoredWhenNotConfigured) {
  proto_config_.Clear();
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  tools:
    - name: create_api_key
      http_rule:
        post: "/v1/{parent=projects/*}/apiKeys"
        body: key
)yaml",
                            proto_config_);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test","key":{"displayName":"display-key"}}}})json");
  request_headers_.setContentLength(request_body.toString().size());

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

class McpJsonRestBridgeStreamingFilterTest : public testing::Test {
public:
  void SetUp() override {
    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
    TestUtility::loadFromYaml(R"yaml(
request_storage_mode: DYNAMIC_METADATA
tool_config:
  tools:
    - name: get_api_key
      http_rule:
        get: "/v1/apiKeys"
      text_content_streaming_enabled: true
)yaml",
                              proto_config);
    ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
    filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    ON_CALL(decoder_callbacks_, filterConfigName())
        .WillByDefault(Return("envoy.filters.http.mcp_json_rest_bridge"));
    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    EXPECT_CALL(encoder_callbacks_, responseHeaders())
        .WillRepeatedly(Return(Http::ResponseHeaderMapOptRef(response_headers_)));
  }

  void sendToolsCallRequest(bool is_stateless_request = false) {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};

    if (is_stateless_request) {
      request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
      request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/call");
      request_headers_.addCopy(Http::LowerCaseString("mcp-name"), "get_api_key");
    }

    ASSERT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

    const std::string request_body =
        is_stateless_request
            ? R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"get_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})json"
            : R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"get_api_key"}})json";

    Buffer::OwnedImpl req(request_body);
    ASSERT_EQ(filter_->decodeData(req, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  }

  McpJsonRestBridgeFilterConfigSharedPtr config_;
  std::unique_ptr<McpJsonRestBridgeFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
};

TEST_F(McpJsonRestBridgeStreamingFilterTest, SingleChunkReturnsFullJsonRpcResponse) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 200
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  response_headers_ = {
      {":status", "200"}, {"content-type", "text/plain"}, {"content-length", "11"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_FALSE(response_headers_.has(Http::Headers::get().ContentLength));

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  Buffer::OwnedImpl chunk("hello world");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(
      nlohmann::json::parse(chunk.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"hello world","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, MultipleChunksAreStreamedCorrectly) {
  sendToolsCallRequest();

  response_headers_ = {{":status", "200"}, {"content-length", "100"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl chunk1("part1");
  EXPECT_EQ(filter_->encodeData(chunk1, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  // First chunk contains the prefix + escaped "part1".
  EXPECT_THAT(chunk1.toString(), testing::StartsWith("{\"id\":"));

  Buffer::OwnedImpl chunk2("part2");
  EXPECT_EQ(filter_->encodeData(chunk2, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  // Middle chunk is just "part2" (no JSON wrapper).
  EXPECT_THAT(chunk2.toString(), StrEq("part2"));

  Buffer::OwnedImpl chunk3("part3");
  EXPECT_EQ(filter_->encodeData(chunk3, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  // Last chunk contains "part3" + the closing suffix.
  EXPECT_THAT(chunk3.toString(), testing::EndsWith("}}"));

  // Reassemble and verify the full JSON-RPC response.
  const std::string full = chunk1.toString() + chunk2.toString() + chunk3.toString();
  EXPECT_EQ(
      nlohmann::json::parse(full),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"part1part2part3","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, StatelessMultipleChunksIncludeResultType) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge
      stateless_proto_config;

  TestUtility::loadFromYaml(R"yaml(
server_info:
  max_supported_protocol_version: "2026-07-28"
tool_config:
  tools:
    - name: get_api_key
      http_rule:
        get: "/v1/apiKeys"
      text_content_streaming_enabled: true
)yaml",
                            stateless_proto_config);

  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(stateless_proto_config));

  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  sendToolsCallRequest(true);

  response_headers_ = {{":status", "200"}, {"content-length", "100"}};

  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl chunk1("part1");
  EXPECT_EQ(filter_->encodeData(chunk1, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk1.toString(), testing::StartsWith("{\"id\":"));

  Buffer::OwnedImpl chunk2("part2");
  EXPECT_EQ(filter_->encodeData(chunk2, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk2.toString(), StrEq("part2"));

  Buffer::OwnedImpl chunk3("part3");
  EXPECT_EQ(filter_->encodeData(chunk3, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk3.toString(), testing::EndsWith("}}"));

  const std::string full = chunk1.toString() + chunk2.toString() + chunk3.toString();

  EXPECT_EQ(
      nlohmann::json::parse(full),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"part1part2part3","type":"text"}],"isError":false,"resultType":"complete"}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, SpecialCharactersAreEscaped) {
  sendToolsCallRequest();

  response_headers_ = {{":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  // Content contains double-quotes, a backslash, a newline, and a tab.
  Buffer::OwnedImpl chunk("{\"key\":\"val\\path\"\n\t}");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/true), Http::FilterDataStatus::Continue);

  const nlohmann::json response = nlohmann::json::parse(chunk.toString());
  EXPECT_EQ(response["id"], 123);
  EXPECT_EQ(response["result"]["isError"], false);
  EXPECT_EQ(response["result"]["content"][0]["text"].get<std::string>(),
            "{\"key\":\"val\\path\"\n\t}");
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, ErrorResponseSetsIsErrorTrue) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_http_status_error",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 500
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  response_headers_ = {{":status", "500"}, {"content-length", "21"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_FALSE(response_headers_.has(Http::Headers::get().ContentLength));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");

  Buffer::OwnedImpl chunk("Internal Server Error");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(
      nlohmann::json::parse(chunk.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"Internal Server Error","type":"text"}],"isError":true}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, UnauthorizedResponsePreservesStatusAndSetsMetadata) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_http_status_error",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 401
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  response_headers_ = {{":status", "401"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(response_headers_.getStatusValue(), "401");

  Buffer::OwnedImpl chunk("Unauthorized");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(
      nlohmann::json::parse(chunk.toString()),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"Unauthorized","type":"text"}],"isError":true}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, TrailersAppendSuffix) {
  sendToolsCallRequest();

  response_headers_ = {{":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl chunk("hello");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  // First chunk should have prefix.
  EXPECT_THAT(chunk.toString(), testing::StartsWith("{\"id\":"));

  // Simulate trailers arriving without end_stream on data.
  Http::TestResponseTrailerMapImpl response_trailers;
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) {
        // Verify the suffix is injected.
        EXPECT_THAT(data.toString(), StrEq(R"(","type":"text"}],"isError":false}})"));
      });

  EXPECT_EQ(filter_->encodeTrailers(response_trailers), Http::FilterTrailersStatus::Continue);
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, TrailersEmptyBodyEmitsPrefixAndSuffix) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 200
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  response_headers_ = {{":status", "200"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  // No data chunks arrive. Trailers arrive; metadata must not be written a second time.
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  Http::TestResponseTrailerMapImpl response_trailers;
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false)).WillOnce([&](Buffer::Instance& data, bool) {
    // Verify both prefix and suffix are injected to form a valid envelope.
    EXPECT_EQ(
        nlohmann::json::parse(data.toString()),
        nlohmann::json::parse(
            R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":false}})json"));
  });

  EXPECT_EQ(filter_->encodeTrailers(response_trailers), Http::FilterTrailersStatus::Continue);
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, HeadersOnly204EmitsSyntheticSuccessResult) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 204
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  const std::string expected =
      R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":false}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "204"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, HeadersOnly5xxEmitsSyntheticErrorResult) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_http_status_error",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 503
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  const std::string expected =
      R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":true}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "503"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeStreamingFilterTest,
       StatelessHeadersOnly204EmitsSyntheticSuccessResultWithResultType) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge
      stateless_proto_config;

  TestUtility::loadFromYaml(R"yaml(
server_info:
  max_supported_protocol_version: "2026-07-28"
tool_config:
  tools:
    - name: get_api_key
      http_rule:
        get: "/v1/apiKeys"
      text_content_streaming_enabled: true
)yaml",
                            stateless_proto_config);

  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(stateless_proto_config));

  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  sendToolsCallRequest(true);

  const std::string expected =
      R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"","type":"text"}],"isError":false,"resultType":"complete"}})json";
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&expected](Buffer::Instance& data, bool) {
        EXPECT_EQ(nlohmann::json::parse(data.toString()), nlohmann::json::parse(expected));
      });

  response_headers_ = {{":status", "204"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq(std::to_string(expected.size())));
  EXPECT_EQ(response_headers_.getStatusValue(), "200");
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, SseResponseStreaming) {
  sendToolsCallRequest();

  Protobuf::Struct expected_response_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 200
  })json",
                            expected_response_metadata);
  EXPECT_CALL(decoder_callbacks_.stream_info_,
              setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                 ProtoEq(expected_response_metadata)));

  response_headers_ = {{":status", "200"}, {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  Buffer::OwnedImpl chunk1("data: {\"a\": 1}\n\n");
  EXPECT_EQ(filter_->encodeData(chunk1, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk1.toString(), testing::StartsWith("{\"id\":123,"));

  Buffer::OwnedImpl chunk2("data: {\"b\": 2}\n\n");
  EXPECT_EQ(filter_->encodeData(chunk2, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk2.toString(), testing::EndsWith("}}"));

  const std::string full = chunk1.toString() + chunk2.toString();
  EXPECT_EQ(
      nlohmann::json::parse(full),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"{\"a\": 1}","type":"text"},{"text":"{\"b\": 2}","type":"text"}],"isError":false}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, StatelessSseResponseStreamingIncludesResultType) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge
      stateless_proto_config;

  TestUtility::loadFromYaml(R"yaml(
server_info:
  max_supported_protocol_version: "2026-07-28"
tool_config:
  tools:
    - name: get_api_key
      http_rule:
        get: "/v1/apiKeys"
      text_content_streaming_enabled: true
)yaml",
                            stateless_proto_config);

  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(stateless_proto_config));

  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  sendToolsCallRequest(true);

  response_headers_ = {{":status", "200"}, {"content-type", "text/event-stream"}};

  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));

  Buffer::OwnedImpl chunk1("data: {\"a\": 1}\n\n");
  EXPECT_EQ(filter_->encodeData(chunk1, /*end_stream=*/false), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk1.toString(), testing::StartsWith("{\"id\":123,"));

  Buffer::OwnedImpl chunk2("data: {\"b\": 2}\n\n");
  EXPECT_EQ(filter_->encodeData(chunk2, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(chunk2.toString(), testing::EndsWith("}}"));

  const std::string full = chunk1.toString() + chunk2.toString();

  EXPECT_EQ(
      nlohmann::json::parse(full),
      nlohmann::json::parse(
          R"json({"id":123,"jsonrpc":"2.0","result":{"content":[{"text":"{\"a\": 1}","type":"text"},{"text":"{\"b\": 2}","type":"text"}],"isError":false,"resultType":"complete"}})json"));
}

TEST_F(McpJsonRestBridgeStreamingFilterTest, SseResponseExceedsMaxResponseBodySize) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
  TestUtility::loadFromYaml(R"yaml(
    request_storage_mode: DYNAMIC_METADATA
    tool_config:
      tools:
        - name: "get_api_key"
          http_rule:
            get: "/v1/apiKeys"
          text_content_streaming_enabled: true
    max_response_body_size: 10
  )yaml",
                            proto_config);
  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  sendToolsCallRequest();

  Protobuf::Struct expected_headers_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_ok",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 200
  })json",
                            expected_headers_metadata);

  Protobuf::Struct expected_error_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_too_large",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 200
  })json",
                            expected_error_metadata);

  {
    testing::InSequence seq;
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_headers_metadata)));
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_error_metadata)));
    EXPECT_CALL(
        encoder_callbacks_,
        sendLocalReply(
            Eq(Http::Code::InternalServerError),
            StrEq(
                R"json({"error":{"code":-32000,"message":"Response body limit exceeded"},"id":123,"jsonrpc":"2.0"})json"),
            _, Eq(Grpc::Status::WellKnownGrpcStatus::Internal),
            StrEq("mcp_json_rest_bridge_filter_streaming_payload_preparation_error")));
  }

  response_headers_ = {{":status", "200"}, {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl chunk("data: too long payload\n\n");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeStreamingFilterTest,
       SseErrorResponseExceedsMaxResponseBodySizePreservesBackendCode) {
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
  TestUtility::loadFromYaml(R"yaml(
    request_storage_mode: DYNAMIC_METADATA
    tool_config:
      tools:
        - name: "get_api_key"
          http_rule:
            get: "/v1/apiKeys"
          text_content_streaming_enabled: true
    max_response_body_size: 10
  )yaml",
                            proto_config);
  ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
  filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  sendToolsCallRequest();

  Protobuf::Struct expected_headers_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_http_status_error",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 502
  })json",
                            expected_headers_metadata);

  Protobuf::Struct expected_error_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_response_too_large",
    "method": "tools/call",
    "params": {
      "name": "get_api_key"
    },
    "backend_response_code": 502
  })json",
                            expected_error_metadata);

  {
    testing::InSequence seq;
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_headers_metadata)));
    EXPECT_CALL(decoder_callbacks_.stream_info_,
                setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge",
                                   ProtoEq(expected_error_metadata)));
    EXPECT_CALL(
        encoder_callbacks_,
        sendLocalReply(
            Eq(Http::Code::InternalServerError),
            StrEq(
                R"json({"error":{"code":-32000,"message":"Response body limit exceeded"},"id":123,"jsonrpc":"2.0"})json"),
            _, Eq(Grpc::Status::WellKnownGrpcStatus::Internal),
            StrEq("mcp_json_rest_bridge_filter_streaming_payload_preparation_error")));
  }

  response_headers_ = {{":status", "502"}, {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(response_headers_.getStatusValue(), "200");

  Buffer::OwnedImpl chunk("data: too long payload\n\n");
  EXPECT_EQ(filter_->encodeData(chunk, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, TraceContextExtractionDisabled) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

class TraceContextExtractionTest : public testing::Test {
public:
  void SetUp() override {
    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
    TestUtility::loadFromYaml(R"yaml(
trace_context_extraction: {}
tool_config:
  tools:
    - name: create_api_key
      http_rule:
        post: "/v1/{parent=projects/*}/apiKeys"
        body: key
)yaml",
                              proto_config);
    ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
    filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    ON_CALL(decoder_callbacks_, filterConfigName())
        .WillByDefault(Return("envoy.filters.http.mcp_json_rest_bridge"));
    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    EXPECT_CALL(encoder_callbacks_, responseHeaders())
        .WillRepeatedly(Return(Http::ResponseHeaderMapOptRef(response_headers_)));
  }

  McpJsonRestBridgeFilterConfigSharedPtr config_;
  std::unique_ptr<McpJsonRestBridgeFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
};

TEST_F(TraceContextExtractionTest, AllTraceHeadersInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("key2=value2"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, TraceParentOnlyInMetaRemovesTracestateButNotBaggage) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  EXPECT_FALSE(request_headers_.has(Http::LowerCaseString("tracestate")));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

TEST_F(TraceContextExtractionTest, NoTraceParentInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"tracestate":"key2=value2","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, BaggageOnlyInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, InvalidTraceparentInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"invalid-traceparent","tracestate":"new=state","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, EmptyTraceparentInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"","tracestate":"new=state","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, InvalidTracestateInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"1key=value"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  EXPECT_FALSE(request_headers_.has(Http::LowerCaseString("tracestate")));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

TEST_F(TraceContextExtractionTest, InvalidBaggageInMeta) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2","baggage":"key name=value"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("key2=value2"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

TEST_F(TraceContextExtractionTest, TraceParentAndTracestateInMetaLeavesBaggageIntact) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("key2=value2"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

TEST_F(TraceContextExtractionTest, TraceHeadersInMetaNoOriginalHeaders) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}},"_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("key2=value2"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("key3=value3"));
}

TEST_F(TraceContextExtractionTest, NoMetaInRequest) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/cloudesf-codelab","key":{"displayName":"display-key"}}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

TEST_F(TraceContextExtractionTest, TraceContextNotExtractedForInitialize) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"traceparent", "00-old-traceparent-00"},
                      {"tracestate", "old-tracestate"},
                      {"baggage", "old-baggage"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  constexpr absl::string_view kExpectedResponse =
      R"json({"id":0,"jsonrpc":"2.0","result":{"capabilities":{"tools":{"listChanged":false}},"protocolVersion":"2025-06-18","serverInfo":{"name":"test-host","version":"1.0.0"}}})json";
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), StrEq(kExpectedResponse), _, _, _));
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18","_meta":{"traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01","tracestate":"key2=value2","baggage":"key3=value3"}}})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("traceparent")), SizeIs(1));
  EXPECT_THAT(
      request_headers_.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
      StrEq("00-old-traceparent-00"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("tracestate")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView(),
              StrEq("old-tracestate"));
  ASSERT_THAT(request_headers_.get(Http::LowerCaseString("baggage")), SizeIs(1));
  EXPECT_THAT(request_headers_.get(Http::LowerCaseString("baggage"))[0]->value().getStringView(),
              StrEq("old-baggage"));
}

class McpHttpMethodFilterTestBase : public testing::Test {
public:
  void SetUp() override {
    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge proto_config;
    proto_config.set_request_storage_mode(envoy::extensions::filters::http::mcp_json_rest_bridge::
                                              v3::McpJsonRestBridge::DYNAMIC_METADATA);
    ASSERT_OK_AND_ASSIGN(config_, McpJsonRestBridgeFilterConfig::create(proto_config));
    filter_ = std::make_unique<McpJsonRestBridgeFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    ON_CALL(decoder_callbacks_, filterConfigName())
        .WillByDefault(Return("envoy.filters.http.mcp_json_rest_bridge"));
    EXPECT_CALL(decoder_callbacks_, requestHeaders())
        .WillRepeatedly(Return(Http::RequestHeaderMapOptRef(request_headers_)));
    EXPECT_CALL(encoder_callbacks_, responseHeaders())
        .WillRepeatedly(Return(Http::ResponseHeaderMapOptRef(response_headers_)));
  }

  McpJsonRestBridgeFilterConfigSharedPtr config_;
  std::unique_ptr<McpJsonRestBridgeFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
};

class McpHttpMethodFilterTest : public McpHttpMethodFilterTestBase,
                                public testing::WithParamInterface<std::string> {};

INSTANTIATE_TEST_SUITE_P(NonPostMethods, McpHttpMethodFilterTest,
                         testing::Values("GET", "PUT", "PATCH", "DELETE", "OPTIONS", "CONNECT",
                                         "TRACE"),
                         [](const testing::TestParamInfo<std::string>& info) {
                           return info.param;
                         });

TEST_P(McpHttpMethodFilterTest, NonPostMethodsReturnMethodNotAllowed) {
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::MethodNotAllowed), StrEq("HTTP Method Not Allowed"), _,
                             Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                             StrEq("mcp_json_rest_bridge_http_request_method_not_post")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_http_request_method_not_post"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, /*end_stream=*/false))
      .WillOnce(testing::SaveArg<0>(&response_headers_));
  request_headers_ = {{":path", "/mcp"}, {":method", GetParam()}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  ASSERT_THAT(response_headers_.get(Http::LowerCaseString("allow")), SizeIs(1));
  EXPECT_THAT(response_headers_.get(Http::LowerCaseString("allow"))[0]->value().getStringView(),
              StrEq("POST"));

  // Simulate how the filter manager passes the local response through the encoder filter chain.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body("HTTP Method Not Allowed");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getStatusValue(), StrEq("405"));
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("text/plain"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq("23"));
  ASSERT_THAT(response_headers_.get(Http::LowerCaseString("allow")), SizeIs(1));
  EXPECT_THAT(response_headers_.get(Http::LowerCaseString("allow"))[0]->value().getStringView(),
              StrEq("POST"));
  EXPECT_THAT(response_body.toString(), StrEq("HTTP Method Not Allowed"));
}

TEST_F(McpHttpMethodFilterTestBase, HeadMethodReturnsHeadersOnlyMethodNotAllowed) {
  decoder_callbacks_.is_head_request_ = true;
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::MethodNotAllowed), StrEq("HTTP Method Not Allowed"), _,
                             Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                             StrEq("mcp_json_rest_bridge_http_request_method_not_post")));

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(R"json({
    "status": "mcp_json_rest_bridge_http_request_method_not_post"
  })json",
                            expected_metadata);

  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, /*end_stream=*/true))
      .WillOnce(testing::SaveArg<0>(&response_headers_));
  EXPECT_CALL(decoder_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, _)).Times(0);

  request_headers_ = {{":path", "/mcp"}, {":method", "HEAD"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::StopIteration);

  // Simulate how the filter manager passes the headers-only HEAD local response through the
  // encoder filter chain.
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::Continue);
  EXPECT_THAT(response_headers_.getStatusValue(), StrEq("405"));
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("text/plain"));
  EXPECT_THAT(response_headers_.getContentLengthValue(), StrEq("23"));
  ASSERT_THAT(response_headers_.get(Http::LowerCaseString("allow")), SizeIs(1));
  EXPECT_THAT(response_headers_.get(Http::LowerCaseString("allow"))[0]->value().getStringView(),
              StrEq("POST"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListPerRouteConfig) {
  proto_config_.Clear();

  auto* static_tool = proto_config_.mutable_tool_config()->add_tools();
  static_tool->set_name("static_tool");
  static_tool->mutable_tool_list_config()->set_title("Static Tool");
  static_tool->mutable_tool_list_config()->set_description("This should be overridden.");

  ASSERT_OK(makeFilter());
  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;

  auto* override_tool_config = override_config.add_tool_config();

  auto* tool1 = override_tool_config->add_tools();
  tool1->set_name("simple_tool");
  tool1->mutable_tool_list_config()->set_title("My Tool");
  tool1->mutable_tool_list_config()->set_description("Does something.");
  tool1->mutable_tool_list_config()->set_input_schema("");

  auto* tool2 = override_tool_config->add_tools();
  tool2->set_name("complex_tool");
  tool2->mutable_tool_list_config()->set_title("Complex \"Tool\"");
  tool2->mutable_tool_list_config()->set_description("Has\\nspecial \"chars\" & \\t stuff.");
  tool2->mutable_tool_list_config()->set_input_schema(
      R"({"type": "object", "properties": {"a": {"type": "string"}}})");

  override_tool_config->mutable_tool_list_local();

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": "req-1"})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-1");

        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 2);

        EXPECT_EQ(tools[0]["name"], "simple_tool");
        EXPECT_EQ(tools[0]["title"], "My Tool");
        EXPECT_EQ(tools[0]["description"], "Does something.");
        EXPECT_EQ(tools[0]["inputSchema"]["type"], "object");

        EXPECT_EQ(tools[1]["name"], "complex_tool");
        EXPECT_EQ(tools[1]["title"], "Complex \"Tool\"");
        EXPECT_EQ(tools[1]["description"], "Has\\nspecial \"chars\" & \\t stuff.");
        EXPECT_EQ(tools[1]["inputSchema"]["type"], "object");
        EXPECT_EQ(tools[1]["inputSchema"]["properties"]["a"]["type"], "string");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListLocalEmpty) {
  proto_config_.Clear();
  proto_config_.mutable_tool_config()->mutable_tool_list_local();
  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": "req-1"})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-1");

        auto tools = parsed_response["result"]["tools"];
        EXPECT_TRUE(tools.empty());

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}
TEST_F(McpJsonRestBridgeFilterTest, ToolsCallPerRouteConfig) {
  proto_config_.Clear();
  auto* static_tool = proto_config_.mutable_tool_config()->add_tools();
  static_tool->set_name("my_tool");
  static_tool->mutable_http_rule()->set_get("/static/path");

  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;
  auto* override_tool = override_config.add_tool_config()->add_tools();
  override_tool->set_name("my_tool");
  override_tool->mutable_http_rule()->set_get("/override/path");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"my_tool","arguments":{}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);

  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/override/path"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsCallPerRouteConfigOverridesStaticTool) {
  proto_config_.Clear();
  auto* static_tool = proto_config_.mutable_tool_config()->add_tools();
  static_tool->set_name("static_only_tool");
  static_tool->mutable_http_rule()->set_get("/static/path");

  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_ = {{":path", "/mcp"},
                      {":method", "POST"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK),
                             StrEq(R"json({"code":-32602,"message":"Unknown tool"})json"), _, _,
                             StrEq("mcp_json_rest_bridge_request_tools_call_tool_name_unknown")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"static_only_tool","arguments":{}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}
TEST_F(McpJsonRestBridgeFilterTest, ToolsListPerRouteConfigOverridesStaticConfig) {
  proto_config_.Clear();
  proto_config_.mutable_tool_config()->mutable_tool_list_http_rule()->set_get("/static/path");

  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;
  override_config.add_tool_config()->mutable_tool_list_http_rule()->set_get("/override/path");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json");
  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/override/path"));
  EXPECT_THAT(request_headers_.getMethodValue(), StrEq("GET"));
}

TEST_F(McpJsonRestBridgeFilterTest, EncodeTrailersWithBufferedBodyToolsList) {
  ASSERT_OK(makeFilter());

  // Simulate a tools/list request to set state.
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  filter_->decodeHeaders(request_headers_, /*end_stream=*/false);
  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":12,"method":"tools/list"})json");
  filter_->decodeData(request_body, /*end_stream=*/true);

  // Simulate response headers arriving without end_stream.
  response_headers_ = {{":status", "200"}, {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // Simulate body chunks arriving without end_stream.
  Buffer::OwnedImpl body_chunk("{\"tools\":[]}");
  EXPECT_EQ(filter_->encodeData(body_chunk, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulate trailers arriving, which should trigger transcoding and injection.
  Http::TestResponseTrailerMapImpl response_trailers;
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) {
        // Verify the injected data is the transcoded JSON-RPC response.
        EXPECT_EQ(
            nlohmann::json::parse(data.toString()),
            nlohmann::json::parse(R"json({"id":12,"jsonrpc":"2.0","result":{"tools":[]}})json"));
      });

  EXPECT_EQ(filter_->encodeTrailers(response_trailers), Http::FilterTrailersStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, EncodeTrailersWithBufferedBodyToolsCall) {
  ASSERT_OK(makeFilter());

  // Simulate a tools/call request to set state.
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  filter_->decodeHeaders(request_headers_, /*end_stream=*/false);
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":345,"method":"tools/call","params":{"name":"get_api_key"}})json");
  filter_->decodeData(request_body, /*end_stream=*/true);

  // Simulate response headers arriving without end_stream.
  response_headers_ = {{":status", "200"}, {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  // Simulate body chunks arriving without end_stream.
  Buffer::OwnedImpl body_chunk(R"({"key":"value"})");
  EXPECT_EQ(filter_->encodeData(body_chunk, /*end_stream=*/false),
            Http::FilterDataStatus::StopIterationNoBuffer);

  // Simulate trailers arriving, which should trigger transcoding and injection.
  Http::TestResponseTrailerMapImpl response_trailers;
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, false)).WillOnce([&](Buffer::Instance& data, bool) {
    // Verify the injected data is the transcoded JSON-RPC response.
    EXPECT_EQ(
        nlohmann::json::parse(data.toString()),
        nlohmann::json::parse(
            R"json({"id":345,"jsonrpc":"2.0","result":{"content":[{"text":"{\"key\":\"value\"}","type":"text"}],"isError":false}})json"));
  });

  EXPECT_EQ(filter_->encodeTrailers(response_trailers), Http::FilterTrailersStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListLocalPerRouteConfig) {
  proto_config_.Clear();
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;
  auto* override_tool_config = override_config.add_tool_config();
  override_tool_config->mutable_tool_list_local();
  auto* tool = override_tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_title("My Local Tool");
  tool->mutable_tool_list_config()->set_description("Does a local thing.");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": "req-2"})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-2");
        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 1);
        EXPECT_EQ(tools[0]["name"], "my_local_tool");
        EXPECT_EQ(tools[0]["title"], "My Local Tool");
        EXPECT_EQ(tools[0]["description"], "Does a local thing.");
        EXPECT_EQ(tools[0]["inputSchema"]["type"], "object");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListLocalStatelessResponseIncludesResultType) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;
  auto* override_tool_config = override_config.add_tool_config();
  override_tool_config->mutable_tool_list_local();
  auto* tool = override_tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_title("My Local Tool");
  tool->mutable_tool_list_config()->set_description("Does a local thing.");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");

  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-2");

        // New 2026-07-28 result fields (with default cacheScope and ttlMs).
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "public");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 0);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 1);
        EXPECT_EQ(tools[0]["name"], "my_local_tool");
        EXPECT_EQ(tools[0]["title"], "My Local Tool");
        EXPECT_EQ(tools[0]["description"], "Does a local thing.");
        EXPECT_EQ(tools[0]["inputSchema"]["type"], "object");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseWithFilterConfigCacheConfigPublicAndTtl) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  auto* tool_config = proto_config_.mutable_tool_config();
  auto* cache_config = tool_config->mutable_tool_list_local()->mutable_cache_config();
  cache_config->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PUBLIC);
  cache_config->mutable_ttl()->set_seconds(300);

  auto* tool = tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_title("My Local Tool");
  tool->mutable_tool_list_config()->set_description("Does a local thing.");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-2");
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "public");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 300000);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 1);
        EXPECT_EQ(tools[0]["name"], "my_local_tool");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseWithPerRouteCacheConfigPrivateAndSubSecondTtl) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      override_config;
  auto* override_tool_config = override_config.add_tool_config();
  auto* cache_config = override_tool_config->mutable_tool_list_local()->mutable_cache_config();
  cache_config->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  cache_config->mutable_ttl()->set_seconds(60);
  cache_config->mutable_ttl()->set_nanos(500000000);

  auto* tool = override_tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_title("My Local Tool");
  tool->mutable_tool_list_config()->set_description("Does a local thing.");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(override_config));

  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-2");
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "private");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 60500);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 1);
        EXPECT_EQ(tools[0]["name"], "my_local_tool");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseInheritsFallbackCacheConfigWhenOmitted) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  auto* exact_config = per_route_proto.add_tool_config();
  exact_config->mutable_default_server_info()->set_host("a.com");
  exact_config->mutable_default_server_info()->set_path("/mcp");
  exact_config->mutable_tool_list_local();
  auto* exact_tool = exact_config->add_tools();
  exact_tool->set_name("tool_exact");
  exact_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  auto* fallback_config = per_route_proto.add_tool_config();
  fallback_config->mutable_default_server_info()->set_path("/mcp");
  auto* fallback_cache = fallback_config->mutable_tool_list_local()->mutable_cache_config();
  fallback_cache->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  fallback_cache->mutable_ttl()->set_seconds(30);
  auto* fallback_tool = fallback_config->add_tools();
  fallback_tool->set_name("tool_fallback");
  fallback_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(per_route_proto));
  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setHost("a.com");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "private");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 30000);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        ASSERT_EQ(tools.size(), 2);
        EXPECT_EQ(tools[0]["name"], "tool_exact");
        EXPECT_EQ(tools[1]["name"], "tool_fallback");
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseExplicitCacheConfigOverridesFallback) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  auto* exact_config = per_route_proto.add_tool_config();
  exact_config->mutable_default_server_info()->set_host("a.com");
  exact_config->mutable_default_server_info()->set_path("/mcp");
  auto* exact_cache = exact_config->mutable_tool_list_local()->mutable_cache_config();
  exact_cache->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PUBLIC);
  exact_cache->mutable_ttl()->set_seconds(300);
  auto* exact_tool = exact_config->add_tools();
  exact_tool->set_name("tool_exact");
  exact_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  auto* fallback_config = per_route_proto.add_tool_config();
  fallback_config->mutable_default_server_info()->set_path("/mcp");
  auto* fallback_cache = fallback_config->mutable_tool_list_local()->mutable_cache_config();
  fallback_cache->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  fallback_cache->mutable_ttl()->set_seconds(0);
  auto* fallback_tool = fallback_config->add_tools();
  fallback_tool->set_name("tool_fallback");
  fallback_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(per_route_proto));
  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setHost("a.com");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "public");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 300000);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        ASSERT_EQ(tools.size(), 2);
        EXPECT_EQ(tools[0]["name"], "tool_exact");
        EXPECT_EQ(tools[1]["name"], "tool_fallback");
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseExplicitEmptyCacheConfigResetsFallbackToDefaults) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  auto* exact_config = per_route_proto.add_tool_config();
  exact_config->mutable_default_server_info()->set_host("a.com");
  exact_config->mutable_default_server_info()->set_path("/mcp");
  exact_config->mutable_tool_list_local()->mutable_cache_config();
  auto* exact_tool = exact_config->add_tools();
  exact_tool->set_name("tool_exact");
  exact_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  auto* fallback_config = per_route_proto.add_tool_config();
  fallback_config->mutable_default_server_info()->set_path("/mcp");
  auto* fallback_cache = fallback_config->mutable_tool_list_local()->mutable_cache_config();
  fallback_cache->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  fallback_cache->mutable_ttl()->set_seconds(30);
  auto* fallback_tool = fallback_config->add_tools();
  fallback_tool->set_name("tool_fallback");
  fallback_tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK_AND_ASSIGN(auto override_ptr, McpJsonRestBridgePerRouteConfig::create(per_route_proto));
  ON_CALL(*decoder_callbacks_.route_, mostSpecificPerFilterConfig)
      .WillByDefault(testing::Return(override_ptr.get()));

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setHost("a.com");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "public");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 0);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");

        auto tools = parsed_response["result"]["tools"];
        ASSERT_EQ(tools.size(), 2);
        EXPECT_EQ(tools[0]["name"], "tool_exact");
        EXPECT_EQ(tools[1]["name"], "tool_fallback");
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseWithCacheScopeOnlyDefaultsTtlToZero) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  auto* tool_config = proto_config_.mutable_tool_config();
  tool_config->mutable_tool_list_local()->mutable_cache_config()->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);

  auto* tool = tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "private");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 0);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalStatelessResponseWithTtlOnlyDefaultsCacheScopeToPublic) {
  proto_config_.Clear();
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  auto* tool_config = proto_config_.mutable_tool_config();
  tool_config->mutable_tool_list_local()->mutable_cache_config()->mutable_ttl()->set_seconds(120);

  auto* tool = tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");
  request_headers_.setCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
  request_headers_.addCopy(Http::LowerCaseString("mcp-method"), "tools/list");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json =
      R"({"jsonrpc":"2.0","method":"tools/list","id":"req-2","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28", "io.modelcontextprotocol/clientCapabilities": {}}}})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_EQ(parsed_response["result"]["cacheScope"], "public");
        EXPECT_EQ(parsed_response["result"]["ttlMs"], 120000);
        EXPECT_EQ(parsed_response["result"]["resultType"], "complete");
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest,
       ToolsListLocalNonStatelessResponseOmitsCacheFieldsEvenWhenConfigured) {
  proto_config_.Clear();
  auto* tool_config = proto_config_.mutable_tool_config();
  auto* cache_config = tool_config->mutable_tool_list_local()->mutable_cache_config();
  cache_config->set_cache_scope(
      envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE);
  cache_config->mutable_ttl()->set_seconds(300);

  auto* tool = tool_config->add_tools();
  tool->set_name("my_local_tool");
  tool->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK(makeFilter());

  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": "req-2"})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body, auto&&, auto&&, auto&&) {
        auto parsed_response = nlohmann::json::parse(body);
        EXPECT_FALSE(parsed_response["result"].contains("cacheScope"));
        EXPECT_FALSE(parsed_response["result"].contains("ttlMs"));
        EXPECT_FALSE(parsed_response["result"].contains("resultType"));
        EXPECT_EQ(parsed_response["result"]["tools"].size(), 1);
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest, ToolsListLocalNoDescription) {
  proto_config_.Clear();
  auto* tool_config = proto_config_.mutable_tool_config();
  tool_config->mutable_tool_list_local();

  auto* tool1 = tool_config->add_tools();
  tool1->set_name("tool_1");
  tool1->mutable_tool_list_config()->set_title("Tool with no description");
  tool1->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  auto* tool2 = tool_config->add_tools();
  tool2->set_name("tool_2");
  tool2->mutable_tool_list_config()->set_title("Tool with a description");
  tool2->mutable_tool_list_config()->set_description("Description.");
  tool2->mutable_tool_list_config()->set_input_schema(R"({"type":"object"})");

  ASSERT_OK(makeFilter());
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(Http::RequestHeaderMapOptRef(request_headers_)));

  request_headers_.setMethod("POST");
  request_headers_.setCopy(Http::LowerCaseString("accept"), "application/json, text/event-stream");
  request_headers_.setPath("/mcp");
  request_headers_.setContentType("application/json");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": "req-2"})";
  Buffer::OwnedImpl data(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_tools_list")))
      .WillOnce([](Http::Code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        auto parsed_response = nlohmann::json::parse(body);

        EXPECT_EQ(parsed_response["jsonrpc"], "2.0");
        EXPECT_EQ(parsed_response["id"], "req-2");
        EXPECT_FALSE(parsed_response["result"].contains("cacheScope"));
        EXPECT_FALSE(parsed_response["result"].contains("ttlMs"));
        EXPECT_FALSE(parsed_response["result"].contains("resultType"));
        auto tools = parsed_response["result"]["tools"];
        EXPECT_EQ(tools.size(), 2);
        EXPECT_EQ(tools[0]["name"], "tool_1");
        EXPECT_EQ(tools[0]["title"], "Tool with no description");
        EXPECT_FALSE(tools[0].contains("description"));
        EXPECT_EQ(tools[0]["inputSchema"]["type"], "object");

        EXPECT_EQ(tools[1]["name"], "tool_2");
        EXPECT_EQ(tools[1]["title"], "Tool with a description");
        EXPECT_EQ(tools[1]["description"], "Description.");
        EXPECT_EQ(tools[1]["inputSchema"]["type"], "object");

        Http::TestResponseHeaderMapImpl headers;
        modify_headers(headers);
        EXPECT_EQ("application/json", headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(data, true));
}

TEST_F(McpJsonRestBridgeFilterTest, DefaultClearRouteCacheIsTrue) {
  ASSERT_OK(makeFilter());
  EXPECT_TRUE(config_->clearRouteCache());
}

TEST_F(McpJsonRestBridgeFilterTest, DisabledClearRouteCacheDoesNotClearForToolCall) {
  proto_config_.set_disable_clear_route_cache(true);
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-project","key":{"displayName":"display-key"}}}})json");
  request_headers_.setContentLength(request_body.toString().size());

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, DisabledClearRouteCacheDoesNotClearForToolsList) {
  proto_config_.set_disable_clear_route_cache(true);
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  Buffer::OwnedImpl request_body(R"json({"jsonrpc":"2.0","id":123,"method":"tools/list"})json");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_EQ(filter_->decodeData(request_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, StatelessToolsCallWithoutMcpProtocolVersionHeaderReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsCallWithMultipleMcpProtocolVersionHeadersReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsCallWithMismatchedMcpProtocolVersionHeaderReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-protocol-version", "2025-11-25"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsCallWithUnsupportedProtocolVersionReturnsBadRequest) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-protocol-version", "1900-01-01"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32022,"data":{"requested":"1900-01-01","supported":["2026-07-28","2025-11-25","2025-06-18","2025-03-26","2024-11-05"]},"message":"Unsupported protocol version"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_unsupported_mcp_version")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"1900-01-01"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(
      R"json({"code":-32022,"data":{"requested":"1900-01-01","supported":["2026-07-28","2025-11-25","2025-06-18","2025-03-26","2024-11-05"]},"message":"Unsupported protocol version"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32022,"data":{"requested":"1900-01-01","supported":["2026-07-28","2025-11-25","2025-06-18","2025-03-26","2024-11-05"]},"message":"Unsupported protocol version"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsCallWithLegacyProtocolVersionInStatelessRequestReturnsBadRequest) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-protocol-version", "2025-11-25"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32022,"data":{"requested":"2025-11-25","supported":["2026-07-28","2025-11-25","2025-06-18","2025-03-26","2024-11-05"]},"message":"Unsupported protocol version"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_unsupported_mcp_version")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsListWithMismatchedMcpProtocolVersionHeaderReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32020,"message":"Header mismatch: MCP-Protocol-Version header does not match request body"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_header_mismatch")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":12,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, StatelessToolsCallWithoutProtocolVersionMetaReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "create_api_key"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32602,"message":"Missing or invalid params._meta field: io.modelcontextprotocol/protocolVersion"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_protocol_version_meta_invalid")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest,
       StatelessToolsCallWithNonStringProtocolVersionMetaReturnsError) {
  proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
      "2026-07-28");
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "tools/call"},
                      {"mcp-name", "create_api_key"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(
              R"json({"code":-32602,"message":"Missing or invalid params._meta field: io.modelcontextprotocol/protocolVersion"})json"),
          _, _, StrEq("mcp_json_rest_bridge_request_mcp_protocol_version_meta_invalid")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","_meta":{"io.modelcontextprotocol/protocolVersion":123}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

constexpr absl::string_view kMissingClientCapabilitiesError =
    R"json({"code":-32602,"message":"Missing required params._meta field: io.modelcontextprotocol/clientCapabilities"})json";
constexpr absl::string_view kInvalidClientCapabilitiesError =
    R"json({"code":-32602,"message":"Invalid params._meta field: io.modelcontextprotocol/clientCapabilities must be an object"})json";

class StatelessClientCapabilitiesTest : public McpJsonRestBridgeFilterTest {
protected:
  void SetUp() override {
    McpJsonRestBridgeFilterTest::SetUp();
    proto_config_.mutable_server_info()->mutable_max_supported_protocol_version()->set_value(
        "2026-07-28");
    ASSERT_OK(makeFilter());
  }

  void setToolsCallHeaders() {
    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {"content-type", "application/json"},
                        {"mcp-method", "tools/call"},
                        {"mcp-name", "create_api_key"},
                        {"mcp-protocol-version", "2026-07-28"},
                        {"accept", "application/json, text/event-stream"}};
  }
};

TEST_F(StatelessClientCapabilitiesTest, EmptyClientCapabilitiesIsAccepted) {
  setToolsCallHeaders();
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/test-codelab/apiKeys"));
}

TEST_F(StatelessClientCapabilitiesTest, MissingClientCapabilitiesReturnsInvalidParams) {
  setToolsCallHeaders();
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::BadRequest), StrEq(kMissingClientCapabilitiesError), _, _,
                     StrEq("mcp_json_rest_bridge_request_mcp_client_capabilities_invalid")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));

  response_headers_ = {{"content-type", "text/plain"}, {"content-length", "123456"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(kMissingClientCapabilitiesError);
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_headers_.getContentTypeValue(), StrEq("application/json"));
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"error":{"code":-32602,"message":"Missing required params._meta field: io.modelcontextprotocol/clientCapabilities"},"id":123,"jsonrpc":"2.0"})json"));
}

TEST_F(StatelessClientCapabilitiesTest,
       MissingClientCapabilitiesTakesPrecedenceOverUnsupportedMethod) {
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {"mcp-method", "resources/list"},
                      {"mcp-protocol-version", "2026-07-28"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::BadRequest), StrEq(kMissingClientCapabilitiesError), _, _,
                     StrEq("mcp_json_rest_bridge_request_mcp_client_capabilities_invalid")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":5,"method":"resources/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

class StatelessNonObjectClientCapabilitiesTest : public StatelessClientCapabilitiesTest,
                                                 public testing::WithParamInterface<std::string> {};

TEST_P(StatelessNonObjectClientCapabilitiesTest, NonObjectClientCapabilitiesReturnsInvalidParams) {
  setToolsCallHeaders();
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Eq(Http::Code::BadRequest), StrEq(kInvalidClientCapabilitiesError), _, _,
                     StrEq("mcp_json_rest_bridge_request_mcp_client_capabilities_invalid")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":123,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/test-codelab","key":{"displayName":"display-key"}},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":)json" +
      GetParam() + "}}}");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
}

INSTANTIATE_TEST_SUITE_P(NonObjectValues, StatelessNonObjectClientCapabilitiesTest,
                         testing::Values("null", "true", "0", R"("elicitation")", "[]"));

TEST_F(McpJsonRestBridgeFilterTest, MissingContentTypeReturnsUnsupportedMediaType) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"accept", "application/json, text/event-stream"}};

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(
      R"json({"status": "mcp_json_rest_bridge_http_request_unsupported_media_type"})json",
      expected_metadata);
  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::UnsupportedMediaType),
                             StrEq("Unsupported Media Type: Content-Type must be application/json"),
                             _, Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                             StrEq("mcp_json_rest_bridge_http_request_unsupported_media_type")));

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  response_headers_ = {{":status", "415"}, {"content-type", "text/plain"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl response_body("Unsupported Media Type: Content-Type must be application/json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_THAT(response_body.toString(),
              StrEq("Unsupported Media Type: Content-Type must be application/json"));
}

TEST_F(McpJsonRestBridgeFilterTest, NonJsonContentTypeReturnsUnsupportedMediaType) {
  for (const absl::string_view content_type :
       {"text/plain", "application/json-patch+json", "application/xml"}) {
    ASSERT_OK(makeFilter());

    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "test-host"},
                        {"content-type", std::string(content_type)},
                        {"accept", "application/json, text/event-stream"}};

    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Eq(Http::Code::UnsupportedMediaType), _, _,
                               Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                               StrEq("mcp_json_rest_bridge_http_request_unsupported_media_type")));

    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
  }
}

TEST_F(McpJsonRestBridgeFilterTest, ContentTypeWithCharsetAndWildcardAcceptIsAccepted) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "APPLICATION/JSON; charset=utf-8"},
                      {"accept", "*/*"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_filter_initialize")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, MissingOrPartialAcceptHeaderReturnsNotAcceptable) {
  const std::vector<Http::TestRequestHeaderMapImpl> invalid_headers = {
      {{":method", "POST"},
       {":path", "/mcp"},
       {":authority", "test-host"},
       {"content-type", "application/json"}},
      {{":method", "POST"},
       {":path", "/mcp"},
       {":authority", "test-host"},
       {"content-type", "application/json"},
       {"accept", "application/json"}},
      {{":method", "POST"},
       {":path", "/mcp"},
       {":authority", "test-host"},
       {"content-type", "application/json"},
       {"accept", "text/event-stream"}},
      {{":method", "POST"},
       {":path", "/mcp"},
       {":authority", "test-host"},
       {"content-type", "application/json"},
       {"accept", "text/plain"}},
  };

  for (const auto& headers : invalid_headers) {
    ASSERT_OK(makeFilter());
    request_headers_ = headers;

    Protobuf::Struct expected_metadata;
    MessageUtil::loadFromJson(
        R"json({"status": "mcp_json_rest_bridge_http_request_not_acceptable"})json",
        expected_metadata);
    EXPECT_CALL(
        decoder_callbacks_.stream_info_,
        setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
    EXPECT_CALL(
        decoder_callbacks_,
        sendLocalReply(Eq(Http::Code::NotAcceptable),
                       StrEq("Not Acceptable: Accept header must include application/json and "
                             "text/event-stream"),
                       _, Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                       StrEq("mcp_json_rest_bridge_http_request_not_acceptable")));

    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);

    response_headers_ = {{":status", "406"}, {"content-type", "text/plain"}};
    EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
  }
}

TEST_F(McpJsonRestBridgeFilterTest, SplitAcceptHeadersAreAccepted) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json"},
                      {"accept", "text/event-stream"}};

  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::OK), _, _, Eq(Grpc::Status::WellKnownGrpcStatus::Ok),
                             StrEq("mcp_json_rest_bridge_filter_initialize")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, DuplicateJsonKeysAllowedByDefault) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/apiKeys"));
}

TEST_F(McpJsonRestBridgeFilterTest, DuplicateTopLevelJsonKeyReturnsParseError) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Protobuf::Struct expected_metadata;
  MessageUtil::loadFromJson(
      R"json({"status": "mcp_json_rest_bridge_request_duplicate_json_keys"})json",
      expected_metadata);
  EXPECT_CALL(
      decoder_callbacks_.stream_info_,
      setDynamicMetadata("envoy.filters.http.mcp_json_rest_bridge", ProtoEq(expected_metadata)));
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"), _,
                             _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/list","method":"tools/call","params":{"name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);

  response_headers_ = {{":status", "400"}, {"content-type", "text/plain"}};
  EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl response_body(R"json({"code":-32700,"message":"Duplicate JSON key"})json");
  EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
            Http::FilterDataStatus::Continue);
  EXPECT_EQ(
      nlohmann::json::parse(response_body.toString()),
      nlohmann::json::parse(
          R"json({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Duplicate JSON key"}})json"));
}

TEST_F(McpJsonRestBridgeFilterTest, DuplicateNestedJsonKeyReturnsParseError) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"), _,
                             _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
}

TEST_F(McpJsonRestBridgeFilterTest, SameKeyInDistinctNestedScopesIsAccepted) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"create_api_key","arguments":{"parent":"projects/p","key":{"name":"k1","items":[{"id":1},{"id":2}]}}}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/projects/p/apiKeys"));
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteRejectDuplicateKeysOverridesGlobalFalse) {
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  TestUtility::loadFromYaml(R"yaml(
reject_duplicate_keys: true
tool_config:
  - tools:
      - name: get_api_key
        http_rule:
          get: "/v1/apiKeys"
)yaml",
                            per_route_proto);
  auto per_route_config = McpJsonRestBridgePerRouteConfig::create(per_route_proto);
  ASSERT_OK(per_route_config);
  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config->get()));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"), _,
                             _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteRejectDuplicateKeysFalseOverridesGlobalTrue) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  TestUtility::loadFromYaml(R"yaml(
reject_duplicate_keys: false
tool_config:
  - tools:
      - name: get_api_key
        http_rule:
          get: "/v1/apiKeys"
)yaml",
                            per_route_proto);
  auto per_route_config = McpJsonRestBridgePerRouteConfig::create(per_route_proto);
  ASSERT_OK(per_route_config);
  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config->get()));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_THAT(request_headers_.getPathValue(), StrEq("/v1/apiKeys"));
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteRejectDuplicateKeysAppliesOnEmptyPerRouteEndpoint) {
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  per_route_proto.mutable_reject_duplicate_keys()->set_value(true);
  auto per_route_config = McpJsonRestBridgePerRouteConfig::create(per_route_proto);
  ASSERT_OK(per_route_config);
  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config->get()));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"), _,
                             _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));
  Buffer::OwnedImpl dup_body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(dup_body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, PerRouteWithoutRejectDuplicateKeysInheritsGlobalTrue) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);
  ASSERT_OK(makeFilter());

  envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute
      per_route_proto;
  TestUtility::loadFromYaml(R"yaml(
tool_config:
  - tools:
      - name: get_api_key
        http_rule:
          get: "/v1/apiKeys"
)yaml",
                            per_route_proto);
  auto per_route_config = McpJsonRestBridgePerRouteConfig::create(per_route_proto);
  ASSERT_OK(per_route_config);
  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(per_route_config->get()));

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::BadRequest),
                             StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"), _,
                             _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));

  Buffer::OwnedImpl body(
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","name":"get_api_key"}})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

TEST_F(McpJsonRestBridgeFilterTest, DuplicateKeysEdgeCasesReturnParseError) {
  proto_config_.mutable_reject_duplicate_keys()->set_value(true);

  const std::vector<absl::string_view> duplicate_bodies = {
      // Duplicate key inside an object nested in an array.
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"get_api_key","arguments":{"items":[{"a":1,"a":2}]}}})json",
      // Unicode-escaped duplicate key (\u006e == 'n').
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"\u006eame":"safe","name":"get_api_key"}})json",
      // Empty duplicate keys.
      R"json({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"get_api_key","arguments":{"":1,"":2}}})json",
      // Duplicate key followed by trailing malformed JSON still rejects as duplicate key.
      R"json({"a":1,"a":2,broken)json",
  };

  for (const absl::string_view raw_body : duplicate_bodies) {
    ASSERT_OK(makeFilter());

    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "test-host"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Eq(Http::Code::BadRequest),
                               StrEq(R"json({"code":-32700,"message":"Duplicate JSON key"})json"),
                               _, _, StrEq("mcp_json_rest_bridge_request_duplicate_json_keys")));

    Buffer::OwnedImpl body(raw_body);
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer)
        << raw_body;
  }
}

TEST_F(McpJsonRestBridgeFilterTest, EndStreamPostChecksContentTypeAndAcceptBeforeEmptyBody) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::UnsupportedMediaType), _, _,
                             Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                             StrEq("mcp_json_rest_bridge_http_request_unsupported_media_type")));
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::StopIteration);

  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"}};
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Eq(Http::Code::NotAcceptable), _, _,
                             Eq(Grpc::Status::WellKnownGrpcStatus::InvalidArgument),
                             StrEq("mcp_json_rest_bridge_http_request_not_acceptable")));
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/true),
            Http::FilterHeadersStatus::StopIteration);
}

TEST_F(McpJsonRestBridgeFilterTest, UnmatchedPathAndPerRouteOnlyWithoutHeadersContinue) {
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"}, {":path", "/other"}, {":authority", "test-host"}};
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  proto_config_.set_per_route_only(true);
  ASSERT_OK(makeFilter());
  request_headers_ = {{":method", "POST"}, {":path", "/mcp"}, {":authority", "test-host"}};
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
}

TEST_F(McpJsonRestBridgeFilterTest, MissingOrInvalidJsonRpcVersionReturnsInvalidRequest) {
  const std::vector<std::string> invalid_bodies = {
      R"json({"id":1,"method":"tools/call","params":{"name":"get_api_key"}})json",
      R"json({"jsonrpc":"1.0","id":1,"method":"tools/call","params":{"name":"get_api_key"}})json",
      R"json({"jsonrpc":2.0,"id":1,"method":"tools/call","params":{"name":"get_api_key"}})json",
  };

  for (const std::string& raw_body : invalid_bodies) {
    ASSERT_OK(makeFilter());

    request_headers_ = {{":method", "POST"},
                        {":path", "/mcp"},
                        {":authority", "test-host"},
                        {"content-type", "application/json"},
                        {"accept", "application/json, text/event-stream"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);

    EXPECT_CALL(
        decoder_callbacks_,
        sendLocalReply(
            Eq(Http::Code::OK),
            StrEq(R"json({"code":-32600,"message":"Invalid or missing jsonrpc version"})json"), _,
            _, StrEq("mcp_json_rest_bridge_request_jsonrpc_version_invalid")));

    Buffer::OwnedImpl body(raw_body);
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer);
    EXPECT_THAT(request_headers_.getPathValue(), StrEq("/mcp"));

    response_headers_ = {{":status", "200"}, {"content-type", "text/plain"}};
    EXPECT_EQ(filter_->encodeHeaders(response_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
    Buffer::OwnedImpl response_body(
        R"json({"code":-32600,"message":"Invalid or missing jsonrpc version"})json");
    EXPECT_EQ(filter_->encodeData(response_body, /*end_stream=*/true),
              Http::FilterDataStatus::Continue);
    EXPECT_EQ(
        nlohmann::json::parse(response_body.toString()),
        nlohmann::json::parse(
            R"json({"jsonrpc":"2.0","id":1,"error":{"code":-32600,"message":"Invalid or missing jsonrpc version"}})json"));
  }
}

TEST_F(McpJsonRestBridgeFilterTest, NotificationMissingJsonRpcVersionReturnsBadRequest) {
  ASSERT_OK(makeFilter());

  request_headers_ = {{":method", "POST"},
                      {":path", "/mcp"},
                      {":authority", "test-host"},
                      {"content-type", "application/json"},
                      {"accept", "application/json, text/event-stream"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(
          Eq(Http::Code::BadRequest),
          StrEq(R"json({"code":-32600,"message":"Invalid or missing jsonrpc version"})json"), _, _,
          StrEq("mcp_json_rest_bridge_request_jsonrpc_version_invalid")));

  Buffer::OwnedImpl body(R"json({"method":"notifications/initialized"})json");
  EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
            Http::FilterDataStatus::StopIterationNoBuffer);
}

} // namespace
} // namespace McpJsonRestBridge
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
