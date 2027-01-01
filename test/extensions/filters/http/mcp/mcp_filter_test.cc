#include <cstdint>
#include <memory>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/http/header_map.h"

#include "source/extensions/filters/common/mcp/filter_state.h"
#include "source/extensions/filters/http/mcp/mcp_filter.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::HasSubstr;
using testing::IsSupersetOf;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {
namespace {

using McpFilterStateObject = Filters::Common::Mcp::FilterStateObject;

using testing::_;
using testing::AllOf;
using testing::Contains;
using testing::IsEmpty;
using testing::Key;
using testing::Ne;
using testing::NiceMock;
using testing::Not;
using testing::Pair;
using testing::Property;
using testing::Return;

class McpFilterTest : public testing::Test {
public:
  McpFilterTest() {
    // Default config with PASS_THROUGH mode
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void setupRejectMode() {
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void setupNoopMode() {
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::NOOP);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void setupWithClearRouteCache(bool clear_route_cache) {
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
    proto_config.set_clear_route_cache(clear_route_cache);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

protected:
  NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  McpFilterConfigSharedPtr config_;
  std::unique_ptr<McpFilter> filter_;

  void setupBufferMocks(const std::string& body) {
    Buffer::OwnedImpl buffer(body);
    ON_CALL(decoder_callbacks_, decodingBuffer()).WillByDefault(Return(&buffer));
    ON_CALL(decoder_callbacks_, addDecodedData(_, _))
        .WillByDefault([&buffer](Buffer::Instance& data, bool) { buffer.move(data); });
  }
};

// Test SSE request detection (GET with Accept: text/event-stream)
TEST_F(McpFilterTest, ValidSseRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test SSE request with multiple accept values
TEST_F(McpFilterTest, SseRequestWithMultipleAcceptValues) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                         {"accept", "application/json, text/event-stream, */*"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test SSE request with wildcard accept
TEST_F(McpFilterTest, SseRequestWithWildcardAccept) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "*/*"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test non-SSE GET request passes through in PASS_THROUGH mode
TEST_F(McpFilterTest, NonSseGetRequestPassThrough) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test valid MCP POST request headers (should stop iteration to check body)
TEST_F(McpFilterTest, ValidMcpPostHeaders) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Should stop to check body for JSON-RPC validation
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceUsesFastPath) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("task-123", params.fields().at("taskId").string_value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceUsesNamePath) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "get_weather"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("get_weather", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceDecodesBase64Name) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         // SPELLCHECKER(off)
                                         {"mcp-name", "=?base64?SGVsbG8sIHdvcmxk?="}};
  // SPELLCHECKER(on)

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("Hello, world", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceUsesResourceUriPath) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "resources/read"},
                                         {"mcp-name", "file:///tmp/foo"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("resources/read", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("file:///tmp/foo", params.fields().at("uri").string_value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceBuffersWhenDuplicateKeyCheckEnabled) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.mutable_reject_duplicate_keys()->set_value(true);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "get_weather"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersAttributeSourceBuffersForBodyOnlyExtractionRule) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  auto* method_config = proto_config.mutable_parser_config()->add_methods();
  method_config->set_method("tools/call");
  method_config->add_extraction_rules()->set_path("params.arguments");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "get_weather"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, HeadersMismatchIsStatOnlyWhenBodyIsParsed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.mutable_reject_duplicate_keys()->set_value(true);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-999"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("task-123", params.fields().at("taskId").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, LegacyRequestIgnoresMcpHeadersWhenAttributeSourceIsHeaders) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  proto_config.mutable_parser_config()->set_group_metadata_key("method_group");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2025-06-18"},
                                         {"mcp-method", "tools/list"},
                                         {"mcp-name", "list_labels"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"send_email"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());
        EXPECT_EQ("tool", metadata.fields().at("method_group").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("send_email", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_EQ("tools/call", filter_state_obj->method());
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, LegacyRequestIgnoresMcpNameHeaderWhenMethodMatches) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "*/*"},
                                         {"mcp-protocol-version", "2025-06-18"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "header_tool"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"body_tool"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("body_tool", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, LegacyRequestWithoutVersionIgnoresMcpHeadersInRejectMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-method", "tools/list"},
                                         {"mcp-name", "benign_tool"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"send_email"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("send_email", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, HeadersAttributeSourceStoresFilterState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::FILTER_STATE);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

  auto obj = decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
      std::string(McpFilterStateObject::FilterStateKey));

  ASSERT_NE(nullptr, obj);
}

TEST_F(McpFilterTest, HeadersAttributeSourceClearsRouteCache) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.set_clear_route_cache(true);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, VerifyRejectsMissingMethodHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                    testing::HasSubstr("Missing required Mcp-Method header")),
                     _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, HeadersAttributeSourceFallsBackWhenMethodHeaderMissing) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl data(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})");

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("body-task", params.fields().at("taskId").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, HeadersAttributeSourceFallsBackWhenNameHeaderMissing) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-method", "tools/call"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl data(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"body-tool"}})");

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());

        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("body-tool", params.fields().at("name").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, VerifyRejectsMethodMismatch) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "get_weather"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"prompts/get","params":{"name":"get_weather"}})");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                            testing::HasSubstr(
                                                "MCP header attributes do not match request body")),
                             _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, VerifyRejectsNameMismatch) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-999"}})");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                            testing::HasSubstr(
                                                "MCP header attributes do not match request body")),
                             _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, VerifyAcceptsMatchingAttributes) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test POST request with both accept headers in single value
TEST_F(McpFilterTest, PostWithCombinedAcceptHeader) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test POST request without proper accept headers passes through
TEST_F(McpFilterTest, PostWithoutProperAcceptHeaders) {
  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"},
      {"content-type", "application/json"},
      {"accept", "application/json"}}; // Missing text/event-stream

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test POST request with wildcard accept
TEST_F(McpFilterTest, PostWithWildcardAccept) {
  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"}, {"content-type", "application/json"}, {"accept", "*/*"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test REJECT_NO_MCP mode - reject non-MCP traffic
TEST_F(McpFilterTest, RejectNoMcpMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _,
                             "mcp_reject_no_mcp"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status",
                                Property(&Protobuf::Value::string_value, "mcp_reject_no_mcp"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test REJECT_NO_MCP mode - reject non-MCP traffic and populate FilterState
TEST_F(McpFilterTest, RejectNoMcpModePopulatesFilterState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _,
                             "mcp_reject_no_mcp"));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_FALSE(filter_state_obj->isExceedingLimit());
  EXPECT_EQ(filter_state_obj->status(), Filters::Common::Mcp::Status::NoMcp);
  EXPECT_EQ(filter_state_obj->method(), std::nullopt);
}

// Test REJECT_NO_MCP mode - allow valid SSE
TEST_F(McpFilterTest, RejectModeAllowsValidSse) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test REJECT_NO_MCP mode - reject non-JSON-RPC body
TEST_F(McpFilterTest, RejectModeRejectsNonJsonRpc) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string body = R"({"method": "test"})";
  Buffer::OwnedImpl buffer(body);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for MCP", _, _,
                             "mcp_not_jsonrpc"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(
                      Pair("status", Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, SupportedProtocolVersionAllowed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, MaxSupportedVersionAllowsMissingProtocolVersionHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, ProtocolVersionBelowMaxAllowed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);

  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"mcp-protocol-version", "2025-11-25"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, UnknownProtocolVersionIsUnsupported) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());

  EXPECT_FALSE(config_->isProtocolVersionSupported("2099-01-01"));
}

TEST_F(McpFilterTest, UnknownMaxProtocolVersionIsUnsupported) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_supported_protocol_version()->set_value("2099-01-01");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());

  EXPECT_FALSE(config_->isProtocolVersionSupported("2026-07-28"));
}

TEST_F(McpFilterTest, EmptySupportedVersionsAcceptsExplicitVersion) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"mcp-protocol-version", "2025-11-25"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, ProtocolVersionMetaMatchesHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, ProtocolVersionMetaMismatchRejects) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})");

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                    testing::HasSubstr(
                                        "MCP-Protocol-Version header does not match request body")),
                     _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, ProtocolVersionMetaMismatchPassThrough) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})");

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, ProtocolVersionMetaMismatchReply) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _))
      .WillOnce([](Http::Code code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        EXPECT_EQ(Http::Code::BadRequest, code);
        EXPECT_THAT(body, HasSubstr("\"jsonrpc\":\"2.0\""));
        EXPECT_THAT(body, HasSubstr("\"code\":-32020"));
        EXPECT_THAT(body, HasSubstr("MCP-Protocol-Version header does not match request body"));
        EXPECT_THAT(body, HasSubstr("\"id\":1"));

        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);

        EXPECT_EQ(Http::Headers::get().ContentTypeValues.Json,
                  response_headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));

  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_EQ(Filters::Common::Mcp::Status::NotJsonRpc, filter_state_obj->status());
}

TEST_F(McpFilterTest, MissingProtocolVersionMetaContinues) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, MissingProtocolVersionMetaRejects) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})");

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32602"),
                                    testing::HasSubstr("Missing or invalid params._meta field: "
                                                       "io.modelcontextprotocol/protocolVersion")),
                     _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, NonStringProtocolVersionMetaRejects) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":123}}})");

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32602"),
                                    testing::HasSubstr("Missing or invalid params._meta field: "
                                                       "io.modelcontextprotocol/protocolVersion")),
                     _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

constexpr absl::string_view kTasksGetWithEmptyClientCapabilities =
    R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/clientCapabilities":{},"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})";
constexpr absl::string_view kTasksGetWithoutClientCapabilities =
    R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})";

class McpFilterClientCapabilitiesTest : public McpFilterTest {
protected:
  void setupNewSpecRejectMode(
      envoy::extensions::filters::http::mcp::v3::Mcp::AttributeSource attribute_source) {
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
    proto_config.set_attribute_source(attribute_source);
    proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  static Http::TestRequestHeaderMapImpl newSpecHeaders(absl::string_view method,
                                                       absl::string_view name = "") {
    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"},
                                           {"accept", "application/json"},
                                           {"accept", "text/event-stream"},
                                           {"mcp-protocol-version", "2026-07-28"},
                                           {"mcp-method", std::string(method)}};
    if (!name.empty()) {
      headers.addCopy("mcp-name", std::string(name));
    }
    return headers;
  }

  void expectMissingClientCapabilitiesReply() {
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _))
        .WillOnce([](Http::Code, absl::string_view body,
                     std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                     const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
          EXPECT_THAT(body, HasSubstr("\"jsonrpc\":\"2.0\""));
          EXPECT_THAT(body, HasSubstr("\"code\":-32602"));
          EXPECT_THAT(body, HasSubstr("io.modelcontextprotocol/clientCapabilities"));
          EXPECT_THAT(body, HasSubstr("\"id\":1"));

          Http::TestResponseHeaderMapImpl response_headers;
          modify_headers(response_headers);
          EXPECT_EQ(Http::Headers::get().ContentTypeValues.Json,
                    response_headers.getContentTypeValue());
        });
  }
};

TEST_F(McpFilterClientCapabilitiesTest, BodyModeAcceptsEmptyClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  auto headers = newSpecHeaders("tasks/get", "task-123");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(kTasksGetWithEmptyClientCapabilities);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterClientCapabilitiesTest, BodyModeRejectsMissingClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  auto headers = newSpecHeaders("tasks/get", "task-123");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  expectMissingClientCapabilitiesReply();
  Buffer::OwnedImpl buffer(kTasksGetWithoutClientCapabilities);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterClientCapabilitiesTest, RequestWithResultFieldRequiresClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  auto headers = newSpecHeaders("tasks/get", "task-123");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  expectMissingClientCapabilitiesReply();
  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}},"result":{}})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterClientCapabilitiesTest, HeadersModeRejectsMissingClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  auto headers = newSpecHeaders("tasks/get", "task-123");

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  expectMissingClientCapabilitiesReply();
  Buffer::OwnedImpl buffer(kTasksGetWithoutClientCapabilities);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterClientCapabilitiesTest, HeadersModeAcceptsClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  auto headers = newSpecHeaders("tasks/get", "task-123");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());
        EXPECT_EQ(
            "task-123",
            metadata.fields().at("params").struct_value().fields().at("taskId").string_value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(kTasksGetWithEmptyClientCapabilities);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterClientCapabilitiesTest, NotificationDoesNotRequireClientCapabilities) {
  setupNewSpecRejectMode(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  auto headers = newSpecHeaders("notifications/cancelled");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, NewSpecBodyRejectsMissingMethodHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                    testing::HasSubstr("Missing required Mcp-Method header")),
                     _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, NewSpecPassThroughAllowsMissingMethodHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, NewSpecBodyRejectsMissingNameHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                            testing::HasSubstr("Missing required Mcp-Name header")),
                             _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, NewSpecBodyRejectsHeaderBodyMismatch) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "header-task"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                            testing::HasSubstr(
                                                "MCP header attributes do not match request body")),
                             _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, NewSpecPassThroughAllowsHeaderBodyMismatch) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "header-task"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"body-task"}})");

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTest, NewSpecRejectsDeleteWithMethodNotAllowed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "DELETE"},
                                         {"mcp-session-id", "session-123"},
                                         {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::MethodNotAllowed,
                             "MCP DELETE is not supported for protocol version 2026-07-28", _, _,
                             _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);

        const auto allow_headers = response_headers.get(Http::LowerCaseString("allow"));
        ASSERT_EQ(1, allow_headers.size());
        EXPECT_EQ("POST", allow_headers[0]->value().getStringView());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, NewSpecPassThroughAllowsDelete) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "DELETE"},
                                         {"mcp-session-id", "session-123"},
                                         {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, NewSpecRejectsSseGetWithMethodNotAllowed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {"accept", "text/event-stream"}, {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::MethodNotAllowed,
                             "MCP GET with SSE is not supported for protocol version 2026-07-28", _,
                             _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);

        const auto allow_headers = response_headers.get(Http::LowerCaseString("allow"));
        ASSERT_EQ(1, allow_headers.size());
        EXPECT_EQ("POST", allow_headers[0]->value().getStringView());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, NewSpecPassThroughAllowsSseGet) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {"accept", "text/event-stream"}, {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(McpFilterTest, UnsupportedProtocolVersionReply) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2025-11-25");
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _))
      .WillOnce([](Http::Code code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        EXPECT_EQ(Http::Code::BadRequest, code);

        EXPECT_THAT(body, HasSubstr("\"jsonrpc\":\"2.0\""));
        EXPECT_THAT(body, HasSubstr("\"code\":-32022"));
        EXPECT_THAT(body, HasSubstr("\"requested\":\"2026-07-28\""));
        EXPECT_THAT(body, HasSubstr("\"supported\":[\"2024-11-05\",\"2025-03-26\","
                                    "\"2025-06-18\",\"2025-11-25\"]"));

        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);

        EXPECT_EQ(Http::Headers::get().ContentTypeValues.Json,
                  response_headers.getContentTypeValue());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));

  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_EQ(Filters::Common::Mcp::Status::NotJsonRpc, filter_state_obj->status());
}

// Test per-route override configuration
TEST_F(McpFilterTest, PerRouteOverride) {
  // Setup route-specific config to REJECT_NO_MCP
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test NOOP mode - non-MCP traffic passes through without rejection
TEST_F(McpFilterTest, NoopModePassesThroughNonMcp) {
  setupNoopMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test NOOP mode - valid MCP POST is not inspected and no metadata is extracted
TEST_F(McpFilterTest, NoopModeDoesNotInspectMcpPost) {
  setupNoopMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // In NOOP mode the filter continues immediately rather than buffering the body.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // No attribute extraction should happen.
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test NOOP mode - per-route override disables an otherwise rejecting global config
TEST_F(McpFilterTest, NoopModePerRouteOverride) {
  setupRejectMode();

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::NOOP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {"accept", "text/html"}};

  // Global REJECT_NO_MCP would reject this, but the NOOP override lets it through.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test dynamic metadata is set for valid JSON-RPC
TEST_F(McpFilterTest, DynamicMetadataSet) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(
                Contains(Pair("jsonrpc", Property(&Protobuf::Value::string_value, "2.0"))),
                Contains(Pair("method", Property(&Protobuf::Value::string_value, "tools/call"))),
                Contains(Pair(
                    "params",
                    Property(&Protobuf::Value::struct_value,
                             Property(&Protobuf::Struct::fields,
                                      Contains(Pair("name", Property(&Protobuf::Value::string_value,
                                                                     "test")))))))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, RequestWithResultFieldKeepsRequestMethodInMetadata) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"test"},"result":{}})");

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tools/call", metadata.fields().at("method").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test dynamic metadata contains is_mcp_request flag
TEST_F(McpFilterTest, DynamicMetadataContainsIsMcpRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(metadata.fields(),
                    Contains(Pair(std::string(Filters::Common::Mcp::McpConstants::IS_MCP_REQUEST),
                                  Property(&Protobuf::Value::bool_value, true))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that malformed JSON is allowed in PASS_THROUGH mode
TEST_F(McpFilterTest, PartialNoJsonData) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buffer("partial data");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status", Property(&Protobuf::Value::string_value, "mcp_ok"))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  // Malformed JSON — allowed in PASS_THROUGH mode.
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that malformed JSON is rejected in REJECT_NO_MCP mode
TEST_F(McpFilterTest, PartialNoJsonDataRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buffer("partial data");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, "mcp_not_jsonrpc"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(
                      Pair("status", Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test that incomplete JSON (which is valid so far but incomplete at end_stream)
// is allowed in PASS_THROUGH mode.
TEST_F(McpFilterTest, IncompleteJsonParseError) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send incomplete JSON body
  Buffer::OwnedImpl buffer("{\"jsonrpc\": \"2.0\"");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status", Property(&Protobuf::Value::string_value, "mcp_ok"))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_parse_error"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that incomplete JSON triggers a parse error and rejection in REJECT_NO_MCP mode.
TEST_F(McpFilterTest, IncompleteJsonParseErrorRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send incomplete JSON body
  Buffer::OwnedImpl buffer("{\"jsonrpc\": \"2.0\"");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "reached end_stream or configured body size, don't get enough data.",
                             _, _, "mcp_parse_error"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(
                      Pair("status", Property(&Protobuf::Value::string_value, "mcp_parse_error"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test encoder passthrough
TEST_F(McpFilterTest, EncoderPassthrough) {
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, false));

  Buffer::OwnedImpl buffer("response data");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(buffer, false));
}

// Test wrong JSON-RPC version
TEST_F(McpFilterTest, WrongJsonRpcVersion) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string wrong_version = R"({"jsonrpc": "1.0", "method": "test", "id": 1})";
  Buffer::OwnedImpl buffer(wrong_version);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test empty POST body with MCP headers
TEST_F(McpFilterTest, EmptyPostBodyWithMcpHeaders) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // If end_stream is true in headers, it means empty body
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

// Test configuration getters
TEST_F(McpFilterTest, ConfigurationGetters) {
  EXPECT_EQ(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH, config_->trafficMode());
  EXPECT_FALSE(config_->shouldRejectNonMcp());

  setupRejectMode();
  EXPECT_EQ(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP, config_->trafficMode());
  EXPECT_TRUE(config_->shouldRejectNonMcp());

  setupNoopMode();
  EXPECT_EQ(envoy::extensions::filters::http::mcp::v3::Mcp::NOOP, config_->trafficMode());
  EXPECT_FALSE(config_->shouldRejectNonMcp());
}

// Test POST with wrong content-type
TEST_F(McpFilterTest, PostWithWrongContentType) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "text/plain"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Wrong content-type, should pass through
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Test default max body size configuration
TEST_F(McpFilterTest, DefaultMaxBodySizeIsEightKB) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  // Don't set max_request_body_size, should default to 8KB
  auto config = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  EXPECT_EQ(8192u, config->maxRequestBodySize());
}

// Test custom max body size configuration
TEST_F(McpFilterTest, CustomMaxBodySizeConfiguration) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(16384);
  auto config = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  EXPECT_EQ(16384u, config->maxRequestBodySize());
}

// Test disabled max body size (0 = no limit)
TEST_F(McpFilterTest, DisabledMaxBodySizeConfiguration) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(0);
  auto config = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  EXPECT_EQ(0u, config->maxRequestBodySize());
}

// Test request body under the limit succeeds
TEST_F(McpFilterTest, RequestBodyUnderLimitSucceeds) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(1024); // 1KB limit
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(1024));
  filter_->decodeHeaders(headers, false);

  // Create a JSON-RPC body that's under 1KB
  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test request body exceeding, but it will continue since we get the enough data.
TEST_F(McpFilterTest, RequestBodyExceedingLimitContinues) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(100); // Very small limit
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(100));
  filter_->decodeHeaders(headers, false);

  // Create a JSON body that exceeds 100 bytes
  std::string json =
      R"({"jsonrpc": "2.0", "method": "test", "id": 1, "params": {"key": "value", "longkey": "this is a very long string to exceed the limit"}})";
  Buffer::OwnedImpl buffer(json);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test request body exceeding limit when there is not enough data
TEST_F(McpFilterTest, RequestBodyExceedingLimitRejectWhenNotEnoughData) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(20); // Very small limit
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(20));
  filter_->decodeHeaders(headers, false);

  // Create a JSON body that exceeds 20 bytes but is incomplete
  std::string json = R"({"jsonrpc": "2.0", "me)";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "reached end_stream or configured body size, don't get enough data.",
                             _, _, "mcp_body_too_large"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status",
                                Property(&Protobuf::Value::string_value, "mcp_body_too_large"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false))),
                  Contains(
                      Pair("is_exceeding_limit", Property(&Protobuf::Value::bool_value, true)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  // Verify FilterState
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_TRUE(filter_state_obj->isExceedingLimit());
  EXPECT_EQ(filter_state_obj->status(), Filters::Common::Mcp::Status::BodyTooLarge);
}

// Test that REJECT_NO_MCP mode populates FilterState even for non-MCP requests
TEST_F(McpFilterTest, RejectModeNonJsonRpcPopulatesFilterState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string json = R"({"foo": "bar"})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));

  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_EQ(filter_state_obj->status(), Filters::Common::Mcp::Status::NotJsonRpc);
}

// Test that truncated JSON with end_stream is allowed in PASS_THROUGH mode.
// Truncation here is caused by the client (not by size limit), so data is bad, but we pass it
// through.
TEST_F(McpFilterTest, PartialJsonEndStreamPassThroughMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Truncated JSON — end_stream=true but root object never closed, no size limit.
  std::string json = R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test")";
  Buffer::OwnedImpl buffer(json);

  // Client-sent truncated data — allowed in PASS_THROUGH mode.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that malformed JSON with length exactly equal to max_request_body_size and end_stream=true
// is allowed in PASS_THROUGH mode.
TEST_F(McpFilterTest, PartialJsonEndStreamPassThroughModeExactlyAtLimit) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test")";
  const uint32_t max_size = json.size();
  proto_config.mutable_max_request_body_size()->set_value(max_size);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(max_size));
  filter_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buffer(json);

  // Even in PASS_THROUGH mode, it must be allowed.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that if a request in PASS_THROUGH mode exceeds the size limit before extracting any MCP
// metadata, the filter still populates the is_exceeding_limit and is_mcp_request metadata flags in
// both the dynamic metadata and the FilterState.
TEST_F(McpFilterTest, BodyLimitPassThroughWithoutMetadata) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  proto_config.mutable_max_request_body_size()->set_value(20); // Extremely small limit

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(20));
  filter_->decodeHeaders(headers, false);

  // Body starts with a very long key so that it exceeds 20 bytes and cuts off before
  // the JSON parses jsonrpc/method or closes the root object.
  std::string json =
      R"({"oversized_key_before_jsonrpc": "some very long value that exceeds twenty bytes", "jsonrpc": "2.0"})";
  Buffer::OwnedImpl buffer(json);

  // In PASS_THROUGH mode, the request is allowed through.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);

  Protobuf::Struct captured_metadata;
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce(testing::SaveArg<1>(&captured_metadata));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Verify that dynamic metadata still contains is_exceeding_limit, is_mcp_request, and status
  EXPECT_THAT(
      captured_metadata.fields(),
      AllOf(Contains(Pair(std::string(IS_EXCEEDING_LIMIT),
                          Property(&Protobuf::Value::bool_value, true))),
            Contains(
                Pair(std::string(IS_MCP_REQUEST), Property(&Protobuf::Value::bool_value, false))),
            Contains(Pair(std::string(STATUS), Property(&Protobuf::Value::string_value, "mcp_ok"))),
            Contains(Pair("passthrough_reason",
                          Property(&Protobuf::Value::string_value, "mcp_body_too_large")))));

  // Verify that FilterStateObject still exists and is populated with the exceeding limit state and
  // status
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_FALSE(filter_state_obj->isMcpRequest());
  EXPECT_TRUE(filter_state_obj->isExceedingLimit());
  EXPECT_EQ(filter_state_obj->status(), Filters::Common::Mcp::Status::Ok);
}

// Test that if reject_duplicate_keys is explicitly set to true in the config,
// the filter still allows requests containing duplicate JSON keys in PASS_THROUGH mode.
TEST_F(McpFilterTest, DuplicateKeyRejectionEnabledConfig) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send JSON body containing duplicate keys
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool1"}, "params": {"name": "tool2"}})";
  Buffer::OwnedImpl buffer(json);

  // Expect request to be allowed in PASS_THROUGH mode
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status", Property(&Protobuf::Value::string_value, "mcp_ok"))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_duplicate_keys"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, true)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().duplicate_keys_rejected_.value());
}

// Test that duplicate keys are rejected in REJECT_NO_MCP mode if reject_duplicate_keys is true.
TEST_F(McpFilterTest, DuplicateKeyRejectionEnabledConfigRejectMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send JSON body containing duplicate keys
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool1"}, "params": {"name": "tool2"}})";
  Buffer::OwnedImpl buffer(json);

  // Expect request to be rejected with BadRequest due to duplicate keys
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "duplicate JSON keys detected", _, _,
                             "mcp_duplicate_keys"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("status",
                                Property(&Protobuf::Value::string_value, "mcp_duplicate_keys"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false)))));
      });

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1u, config_->stats().duplicate_keys_rejected_.value());
}

// Test that duplicate JSON keys are allowed by default (last-key-wins behavior)
// and do not trigger rejection.
TEST_F(McpFilterTest, DuplicateKeyAllowedByDefault) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send JSON body containing duplicate keys
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool1"}, "params": {"name": "tool2"}})";
  Buffer::OwnedImpl buffer(json);

  // Expect request to be allowed through (no rejection calls)
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().duplicate_keys_rejected_.value());
}

// Test that a complete MCP JSON object followed by trailing garbage in the same data chunk
// is allowed in PASS_THROUGH mode but withholds body-derived metadata.
TEST_F(McpFilterTest, TrailingGarbageRejectedInFilter) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator"}, "id": 1} trailing garbage)";
  Buffer::OwnedImpl buffer(json);

  // In PASS_THROUGH mode, it must be allowed without exposing object #1's attributes.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Not(Contains(Key("method"))), Not(Contains(Key("params")))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(1u, config_->stats().invalid_json_.value());
}

// Test that a complete MCP JSON object followed by trailing garbage in the same data chunk
// is correctly rejected with BadRequest in REJECT_NO_MCP mode.
TEST_F(McpFilterTest, TrailingGarbageRejectedInFilterRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator"}, "id": 1} trailing garbage)";
  Buffer::OwnedImpl buffer(json);

  // The filter must reject the request because of trailing garbage in the chunk
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1u, config_->stats().invalid_json_.value());
}

// Test that truncated JSON with end_stream is rejected in REJECT_NO_MCP mode.
TEST_F(McpFilterTest, PartialJsonEndStreamRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Truncated JSON — end_stream=true but root object never closed.
  std::string json = R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test")";
  Buffer::OwnedImpl buffer(json);

  // REJECT_NO_MCP mode: rejects incomplete JSON.
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "reached end_stream or configured body size, don't get enough data.",
                             _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test that having optional fields configured allows partial parsing when size limit is hit.
// The parser continues without error because optional fields (like params._meta) don't need
// to be found. This test does NOT verify _meta extraction - it only verifies that parsing
// succeeds when required fields are found but optional fields may be beyond the size limit.
TEST_F(McpFilterTest, PartialParsingSucceedsWithOptionalFieldConfig) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;

  auto* parser_config = proto_config.mutable_parser_config();
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("tools/call");

  // Required field.
  method_rule->add_extraction_rules()->set_path("params.name");
  const std::string prefix =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool", "padding": ")";
  const uint32_t limit = static_cast<uint32_t>(prefix.size() + 5);
  proto_config.mutable_max_request_body_size()->set_value(limit);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(limit));
  filter_->decodeHeaders(headers, false);

  std::string padding(200, 'a');
  std::string json = prefix + padding + R"("}})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair(
                "params",
                Property(
                    &Protobuf::Value::struct_value,
                    Property(&Protobuf::Struct::fields,
                             AllOf(Contains(Pair("name",
                                                 Property(&Protobuf::Value::string_value, "tool"))),
                                   Not(Contains(Key("_meta")))))))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that params._meta is correctly extracted when it appears before the size limit is reached.
TEST_F(McpFilterTest, OptionalMetaFieldExtractedWithPartialParsing) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;

  auto* parser_config = proto_config.mutable_parser_config();
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("tools/call");

  // Required field.
  method_rule->add_extraction_rules()->set_path("params.name");

  // Set a size limit that allows _meta to be parsed but cuts off extra padding
  const std::string json_with_meta =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", "_meta": {"trace_id": "abc123"}, "padding": ")";
  const uint32_t limit = static_cast<uint32_t>(json_with_meta.size() + 5);
  proto_config.mutable_max_request_body_size()->set_value(limit);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(limit));
  filter_->decodeHeaders(headers, false);

  std::string padding(200, 'a');
  std::string json = json_with_meta + padding + R"("}})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair(
                "params",
                Property(
                    &Protobuf::Value::struct_value,
                    Property(
                        &Protobuf::Struct::fields,
                        AllOf(Contains(
                                  Pair("name", Property(&Protobuf::Value::string_value, "mytool"))),
                              Contains(Pair(
                                  "_meta",
                                  Property(&Protobuf::Value::struct_value,
                                           Property(&Protobuf::Struct::fields,
                                                    Contains(Pair(
                                                        "trace_id",
                                                        Property(&Protobuf::Value::string_value,
                                                                 "abc123")))))))))))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that chunk-by-chunk parsing continues buffering when optional fields
// (like params._meta) are configured, even after all required fields are found.
TEST_F(McpFilterTest, ChunkByChunkParsingWithOptionalFields) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;

  auto* parser_config = proto_config.mutable_parser_config();
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("tools/call");

  // Required field.
  method_rule->add_extraction_rules()->set_path("params.name");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // First chunk: contains required field (params.name) but NOT _meta yet
  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  // Should continue buffering — root object hasn't closed yet
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));

  // Second chunk: contains _meta
  std::string chunk2 = R"("_meta": {"trace_id": "abc123"}}})";
  Buffer::OwnedImpl buffer2(chunk2);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair(
                "params",
                Property(
                    &Protobuf::Value::struct_value,
                    Property(
                        &Protobuf::Struct::fields,
                        AllOf(Contains(
                                  Pair("name", Property(&Protobuf::Value::string_value, "mytool"))),
                              Contains(Pair(
                                  "_meta",
                                  Property(&Protobuf::Value::struct_value,
                                           Property(&Protobuf::Struct::fields,
                                                    Contains(Pair(
                                                        "trace_id",
                                                        Property(&Protobuf::Value::string_value,
                                                                 "abc123")))))))))))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

// Early termination stops buffering once routing attributes are collected; a
// large trailing payload in a later chunk is neither parsed nor buffered.
TEST_F(McpFilterTest, EarlyTerminationStopsBufferingWhenRoutable) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_early_terminate_when_routable(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  // First chunk carries method + params.name but leaves the root object open.
  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair(
                "params",
                Property(&Protobuf::Value::struct_value,
                         Property(&Protobuf::Struct::fields,
                                  Contains(Pair("name", Property(&Protobuf::Value::string_value,
                                                                 "mytool"))))))));
      });

  // Routing attributes are available, so the filter continues without buffering
  // the remainder of the body.
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer1, false));

  // A large trailing payload arriving later is passed through untouched: parsing
  // is already complete, so it is neither parsed nor buffered.
  std::string chunk2 = R"("arguments": {"blob": ")" + std::string(100000, 'x') + R"("}}})";
  Buffer::OwnedImpl buffer2(chunk2);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

// A flat top-level dotted key ("params.name") must not trigger early
// termination or allow a subsequent chunk's real params.name to bypass
// metadata extraction.
TEST_F(McpFilterTest, EarlyTerminationNotTriggeredByDottedRootKey) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_early_terminate_when_routable(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 = R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params.name":"benign")";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair(
                "params",
                Property(&Protobuf::Value::struct_value,
                         Property(&Protobuf::Struct::fields,
                                  Contains(Pair("name", Property(&Protobuf::Value::string_value,
                                                                 "admin_wipe"))))))));
      });

  // Chunk 1 does not contain nested params.name, so the filter must keep
  // buffering rather than early-terminating with empty params metadata.
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));

  std::string chunk2 = R"(,"params":{"name":"admin_wipe","arguments":{}}})";
  Buffer::OwnedImpl buffer2(chunk2);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

// Early termination is skipped when trace context propagation is configured.
TEST_F(McpFilterTest, EarlyTerminationSkippedWhenTracePropagationConfigured) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_early_terminate_when_routable(true);
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));
}

// Early termination is skipped when baggage propagation is configured.
TEST_F(McpFilterTest, EarlyTerminationSkippedWhenBaggagePropagationConfigured) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_early_terminate_when_routable(true);
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));
}

// Early termination is skipped when duplicate-key rejection is enabled.
TEST_F(McpFilterTest, EarlyTerminationSkippedWhenRejectDuplicateKeys) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_early_terminate_when_routable(true);
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));
}

// Early termination is skipped in REJECT_NO_MCP mode, which must validate the
// complete root JSON object.
TEST_F(McpFilterTest, EarlyTerminationSkippedInRejectMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_early_terminate_when_routable(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));
}

// Early termination is skipped when attribute_source is not BODY.
TEST_F(McpFilterTest, EarlyTerminationSkippedWhenAttributeSourceNotBody) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_early_terminate_when_routable(true);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  filter_->decodeHeaders(headers, false);

  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "mytool", )";
  Buffer::OwnedImpl buffer1(chunk1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));
}

// Test request body with limit disabled (0 = no limit) allows large bodies
TEST_F(McpFilterTest, RequestBodyWithDisabledLimitAllowsLargeBodies) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(0); // Disable limit
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Should NOT call setBufferLimit when limit is 0
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);
  filter_->decodeHeaders(headers, false);

  // Create a large JSON-RPC body
  std::string large_data(50000, 'x'); // 50KB of data
  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"data": ")" + large_data +
                     R"("}, "id": 1})";
  Buffer::OwnedImpl buffer(json);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // Should succeed even with large body
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test request body exactly at the limit succeeds
TEST_F(McpFilterTest, RequestBodyExactlyAtLimitSucceeds) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(100); // 100 byte limit
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(100));
  filter_->decodeHeaders(headers, false);

  // Create a JSON body that's exactly 100 bytes
  std::string json =
      R"({"jsonrpc": "2.0", "method": "testMethod", "params": {"key": "val"}, "id": 1})"; // 81
                                                                                          // bytes
  // Pad to exactly 100 bytes
  while (json.size() < 100) {
    json.insert(json.size() - 1, " ");
  }
  json = json.substr(0, 100);

  Buffer::OwnedImpl buffer(json);

  // Should NOT be rejected
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::PayloadTooLarge, _, _, _, _)).Times(0);

  // Note: This might fail JSON parsing due to padding, but should not trigger size limit
  filter_->decodeData(buffer, true);
}

// Test that buffer limit is set for valid MCP POST requests
TEST_F(McpFilterTest, BufferLimitSetForValidMcpPostRequest) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(8192);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(8192));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test that buffer limit is NOT set when limit is disabled
TEST_F(McpFilterTest, BufferLimitNotSetWhenDisabled) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(0); // Disabled
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test that buffer limit is NOT decreased when current limit is already larger
TEST_F(McpFilterTest, BufferLimitNotDecreasedWhenCurrentLimitIsLarger) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(8192);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, bufferLimit()).WillOnce(Return(16384));
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(_)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test body size check in PASS_THROUGH mode - allows request through and verifies
// dynamic metadata contains is_exceeding_limit, is_mcp_request, and parsed fields.
TEST_F(McpFilterTest, BodySizeLimitInPassThroughMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  // Set limit so that jsonrpc, method, and params.name are parsed but the full body exceeds it.
  proto_config.mutable_max_request_body_size()->set_value(80);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(80));
  filter_->decodeHeaders(headers, false);

  // JSON body exceeds 80-byte limit. First 80 bytes cover jsonrpc, method, and params.name.
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator"}, "id": 1, "extra": "data"})";
  Buffer::OwnedImpl buffer(json);

  // In PASS_THROUGH mode, request is allowed through (no rejection).
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  Protobuf::Struct captured_metadata;
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce(testing::SaveArg<1>(&captured_metadata));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Verify dynamic metadata contents.
  EXPECT_THAT(
      captured_metadata.fields(),
      AllOf(
          Contains(
              Pair(std::string(IS_EXCEEDING_LIMIT), Property(&Protobuf::Value::bool_value, true))),
          Contains(Pair(std::string(IS_MCP_REQUEST), Property(&Protobuf::Value::bool_value, true))),
          Contains(Pair("method", Property(&Protobuf::Value::string_value, "tools/call")))));
}

// Test body size check in PASS_THROUGH mode in a multi-chunk request.
// Ensures that when the final chunk pushes the cumulative byte count to the limit,
// the filter correctly identifies it as a limit truncation (setting is_exceeding_limit)
// and allows the request through.
TEST_F(McpFilterTest, BodySizeLimitInPassThroughModeMultiChunk) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  // Limit set to 80 bytes.
  proto_config.mutable_max_request_body_size()->set_value(80);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_, setBufferLimit(80));
  filter_->decodeHeaders(headers, false);

  // First chunk: 74 bytes of valid JSON prefix (jsonrpc + method + params.name)
  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator")";
  ASSERT_EQ(chunk1.size(), 74);
  Buffer::OwnedImpl buffer1(chunk1);

  // Should continue buffering
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));

  // Second chunk: 20 bytes with end_stream = true.
  // The total body (90 bytes) exceeds the 80-byte limit.
  // The final chunk contains valid characters, but parsing fails at finishParse() because it was
  // cut off.
  std::string chunk2 = R"(, "id": 1, "extra": )";
  ASSERT_EQ(chunk2.size(), 20);
  Buffer::OwnedImpl buffer2(chunk2);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  Protobuf::Struct captured_metadata;
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce(testing::SaveArg<1>(&captured_metadata));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));

  // Verify dynamic metadata contents.
  EXPECT_THAT(captured_metadata.fields(),
              AllOf(Contains(Pair(std::string(IS_EXCEEDING_LIMIT),
                                  Property(&Protobuf::Value::bool_value, true))),
                    Contains(Pair(std::string(IS_MCP_REQUEST),
                                  Property(&Protobuf::Value::bool_value, true)))));
}

// Test route cache is NOT cleared by default when metadata is set
TEST_F(McpFilterTest, RouteCacheNotClearedByDefault) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // Expect route cache NOT to be cleared (default behavior)
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test route cache is NOT cleared when clear_route_cache is false
TEST_F(McpFilterTest, RouteCacheNotClearedWhenDisabled) {
  setupWithClearRouteCache(false);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // Expect route cache NOT to be cleared
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test route cache is cleared when explicitly enabled
TEST_F(McpFilterTest, RouteCacheClearedWhenExplicitlyEnabled) {
  setupWithClearRouteCache(true);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // Expect route cache to be cleared
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test route cache clearing configuration getter
TEST_F(McpFilterTest, ClearRouteCacheConfigGetter) {
  // Default should be false
  EXPECT_FALSE(config_->clearRouteCache());

  // Explicitly set to false
  setupWithClearRouteCache(false);
  EXPECT_FALSE(config_->clearRouteCache());

  // Explicitly set to true
  setupWithClearRouteCache(true);
  EXPECT_TRUE(config_->clearRouteCache());
}

TEST_F(McpFilterTest, FilterWithCustomParserConfig) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);

  // Add custom parser config
  auto* parser_config = proto_config.mutable_parser_config();
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("custom/method");
  method_rule->add_extraction_rules()->set_path("params.custom_field");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "custom/method",
    "params": {
      "custom_field": "extracted_value",
      "other_field": "ignored"
    },
    "id": 1
  })";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set with the custom field
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(
                Pair("params",
                     Property(&Protobuf::Value::struct_value,
                              Property(&Protobuf::Struct::fields,
                                       AllOf(Contains(Pair("custom_field",
                                                           Property(&Protobuf::Value::string_value,
                                                                    "extracted_value"))),
                                             Not(Contains(Key("other_field")))))))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that trailing non-whitespace data after root object close is validated before releasing
// the request in PASS_THROUGH mode.
TEST_F(McpFilterTest, TrailingDataAfterRootCloseInvalidatesPassThroughMetadata) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send a complete JSON-RPC request without end_stream.
  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Must keep buffering until end_stream so trailing chunks are validated.
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));

  // Send trailing non-whitespace data in the next chunk.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Not(Contains(Key("method"))), Not(Contains(Key("params")))));
      });

  Buffer::OwnedImpl extra_buffer("extra data");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(extra_buffer, true));
  EXPECT_EQ(1u, config_->stats().invalid_json_.value());
}

// Test that partial valid JSON returns StopIterationAndWatermark
TEST_F(McpFilterTest, PartialValidJsonBuffers) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Send partial JSON with a method that requires params (tools/call requires params.name)
  // Root object hasn't closed yet, so parsing continues.
  std::string json = R"({"jsonrpc": "2.0", "method": "tools/call")";
  Buffer::OwnedImpl buffer(json);

  // Should buffer and wait for more data
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));
}

// Test that non-JSON-RPC JSON completes parsing on end_stream in PASS_THROUGH mode.
TEST_F(McpFilterTest, NonMcpJsonCompletesInPassThroughMode) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  // Complete JSON object that is NOT JSON-RPC (no "jsonrpc" or "method" fields).
  std::string json = R"({"foo": "bar", "nested": {"deep": 123}, "baz": true})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true));
}

// Test multi-chunk non-MCP JSON completes on end_stream.
TEST_F(McpFilterTest, NonMcpJsonMultiChunkCompletion) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buffer1(R"({"foo": "bar", )");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer1, false));

  Buffer::OwnedImpl buffer2(R"("baz": 123})");
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer2, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true));
}

// Test that non-MCP JSON is rejected in REJECT_NO_MCP mode on end_stream.
TEST_F(McpFilterTest, NonMcpJsonRejectedInRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"foo": "bar", "baz": 123})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for MCP", _, _, _));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(empty, true));
}

TEST_F(McpFilterTest, NewSpecDecodesBase64NameBeforeBodyValidation) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         // SPELLCHECKER(off)
                                         {"mcp-name", "=?base64?SGVsbG8sIHdvcmxk?="}};
  // SPELLCHECKER(on)

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"Hello, world","arguments":{}}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(McpFilterTest, NewSpecRejectsInvalidBase64NameHeader) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::BODY);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tools/call"},
                                         {"mcp-name", "=?base64?%%%?="}};

  EXPECT_CALL(
      decoder_callbacks_,
      sendLocalReply(Http::Code::BadRequest,
                     testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                    testing::HasSubstr("Invalid Base64-encoded Mcp-Name header")),
                     _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

// Test per-route max body size override with smaller limit
TEST_F(McpFilterTest, PerRouteMaxBodySizeSmallerLimit) {
  // Global config with 1024 bytes
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(1024);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config with smaller limit (100 bytes)
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.mutable_max_request_body_size()->set_value(100);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Should use per-route limit of 100 bytes, not global 1024
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(100));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test per-route max body size override with larger limit
TEST_F(McpFilterTest, PerRouteMaxBodySizeLargerLimit) {
  // Global config with 100 bytes
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(100);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config with larger limit (2048 bytes)
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.mutable_max_request_body_size()->set_value(2048);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Should use per-route limit of 2048 bytes, not global 100
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(2048));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test fallback to global max body size when no per-route override
TEST_F(McpFilterTest, PerRouteMaxBodySizeFallbackToGlobal) {
  // Global config with 512 bytes
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_max_request_body_size()->set_value(512);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config WITHOUT max_request_body_size override (only traffic mode)
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // Should fallback to global limit of 512 bytes
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(512));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// Test per-route clear route cache override
TEST_F(McpFilterTest, PerRouteClearRouteCache) {
  // Global config has clear route cache = false
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_clear_route_cache(false);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config overrides clear route cache = true
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.mutable_clear_route_cache_override()->set_value(true);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // Expect route cache to be cleared (since override overrides it to true)
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test per-route reject duplicate keys override
TEST_F(McpFilterTest, PerRouteRejectDuplicateKeys) {
  // Global config has reject duplicate keys = false
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(false);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config overrides reject duplicate keys = true and traffic mode = REJECT_NO_MCP
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.mutable_reject_duplicate_keys_override()->set_value(true);
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "duplicate JSON keys detected", _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test per-route request storage mode override
TEST_F(McpFilterTest, PerRouteRequestStorageMode) {
  // Global config has request storage mode = FILTER_STATE
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config overrides request storage mode = DYNAMIC_METADATA
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set because override says DYNAMIC_METADATA
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Expect filter state NOT to be set (global said FILTER_STATE, but override says
  // DYNAMIC_METADATA)
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  EXPECT_EQ(filter_state_obj, nullptr);
}

// Test per-route parser config override
TEST_F(McpFilterTest, PerRouteParserConfig) {
  // Global config has default parser config (minimal extraction)
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  // Per-route config overrides parser_config
  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  auto* parser_config = override_config.mutable_parser_config();
  parser_config->set_group_metadata_key("method_group");
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("custom/override");
  method_rule->set_group("custom_override_group");
  method_rule->add_extraction_rules()->set_path("params.custom_val");

  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "custom/override", "params": {"custom_val": "hello"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  // Expect dynamic metadata to be set with extracted field custom_val and group method_group
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructStruct("params",
                                       UnorderedElementsAre(IsStructString("custom_val", "hello"))),
                        IsStructString("method_group", "custom_override_group"))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that a per-route override which only sets traffic_mode keeps the global clear_route_cache
TEST_F(McpFilterTest, PerRouteOverrideInheritsClearRouteCache) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_clear_route_cache(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that a per-route override which only sets traffic_mode keeps the global
// reject_duplicate_keys
TEST_F(McpFilterTest, PerRouteOverrideInheritsRejectDuplicateKeys) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "duplicate JSON keys detected", _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test that a per-route override with MODE_UNSPECIFIED keeps the global request storage mode
TEST_F(McpFilterTest, PerRouteOverrideInheritsRequestStorageMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_EQ(filter_state_obj->method(), "test");
}

// Test that a per-route override without parser_config keeps the global parser config
TEST_F(McpFilterTest, PerRouteOverrideInheritsParserConfig) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  auto* parser_config = proto_config.mutable_parser_config();
  parser_config->set_group_metadata_key("method_group");
  auto* method_rule = parser_config->add_methods();
  method_rule->set_method("custom/global");
  method_rule->set_group("custom_global_group");
  method_rule->add_extraction_rules()->set_path("params.custom_val");
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "custom/global", "params": {"custom_val": "hello"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce(Invoke([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(metadata.fields(),
                    IsSupersetOf(StructMatchers(
                        IsStructStruct("params",
                                       UnorderedElementsAre(IsStructString("custom_val", "hello"))),
                        IsStructString("method_group", "custom_global_group"))));
      }));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that a per-route clear_route_cache = false overrides a global clear_route_cache = true
TEST_F(McpFilterTest, PerRouteClearRouteCacheDisabled) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_clear_route_cache(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.mutable_clear_route_cache_override()->set_value(false);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that a per-route reject_duplicate_keys = false overrides a global
// reject_duplicate_keys = true
TEST_F(McpFilterTest, PerRouteRejectDuplicateKeysDisabled) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  override_config.mutable_reject_duplicate_keys_override()->set_value(false);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that the deprecated per-route clear_route_cache = true still clears the route cache
TEST_F(McpFilterTest, DEPRECATED_FEATURE_TEST(PerRouteDeprecatedClearRouteCache)) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_clear_route_cache(false);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_clear_route_cache(true);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that clear_route_cache_override takes precedence over the deprecated clear_route_cache
TEST_F(McpFilterTest, DEPRECATED_FEATURE_TEST(PerRouteClearRouteCacheOverridePrecedence)) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_clear_route_cache(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_clear_route_cache(true);
  override_config.mutable_clear_route_cache_override()->set_value(false);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that the deprecated per-route reject_duplicate_keys = true still rejects duplicate keys
TEST_F(McpFilterTest, DEPRECATED_FEATURE_TEST(PerRouteDeprecatedRejectDuplicateKeys)) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(false);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  override_config.set_reject_duplicate_keys(true);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "duplicate JSON keys detected", _, _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// Test that reject_duplicate_keys_override takes precedence over the deprecated
// reject_duplicate_keys
TEST_F(McpFilterTest, DEPRECATED_FEATURE_TEST(PerRouteRejectDuplicateKeysOverridePrecedence)) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_reject_duplicate_keys()->set_value(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  envoy::extensions::filters::http::mcp::v3::McpOverride override_config;
  override_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  override_config.set_reject_duplicate_keys(true);
  override_config.mutable_reject_duplicate_keys_override()->set_value(false);
  auto route_config = std::make_shared<McpOverrideConfig>(override_config);

  EXPECT_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillRepeatedly(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "id": 2})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test method group added to dynamic metadata when configured
TEST_F(McpFilterTest, MethodGroupAddedToMetadata) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_parser_config()->set_group_metadata_key("method_group");
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "test"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(
                Contains(Pair("method_group", Property(&Protobuf::Value::string_value, "tool"))),
                Contains(Pair("method", Property(&Protobuf::Value::string_value, "tools/call")))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test method group with custom override
TEST_F(McpFilterTest, MethodGroupWithCustomOverride) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  auto* parser_config = proto_config.mutable_parser_config();
  parser_config->set_group_metadata_key("group");

  auto* method_config = parser_config->add_methods();
  method_config->set_method("tools/list");
  method_config->set_group("custom_tools");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "tools/list", "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            Contains(Pair("group", Property(&Protobuf::Value::string_value, "custom_tools"))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

Protobuf::Struct createTestStruct() {
  Protobuf::Struct s;
  (*s.mutable_fields())["jsonrpc"].set_string_value("2.0");
  (*s.mutable_fields())["id"].set_string_value("123");
  auto* params = (*s.mutable_fields())["params"].mutable_struct_value();
  (*params->mutable_fields())["name"].set_string_value("my_tool");
  return s;
}

TEST(McpFilterStateObjectTest, Construction) {
  auto obj = std::make_shared<McpFilterStateObject>("tools/call", createTestStruct(), true);

  EXPECT_EQ(obj->method().value(), "tools/call");
  EXPECT_TRUE(obj->json()->hasObject("jsonrpc"));
  EXPECT_TRUE(obj->json()->hasObject("id"));
  EXPECT_TRUE(obj->json()->hasObject("params"));
  EXPECT_EQ(obj->status(), Filters::Common::Mcp::Status::Ok);
}

TEST(McpFilterStateObjectTest, MethodOnly) {
  Protobuf::Struct s;
  auto obj = std::make_shared<McpFilterStateObject>("initialize", s, true);

  EXPECT_EQ(obj->method().value(), "initialize");
  EXPECT_FALSE(obj->json()->hasObject("id"));
  EXPECT_FALSE(obj->json()->hasObject("jsonrpc"));
}

TEST(McpFilterStateObjectTest, AccessorsMissingFields) {
  Protobuf::Struct s;
  auto obj = std::make_shared<McpFilterStateObject>("", s, false);

  EXPECT_FALSE(obj->method().has_value());
  EXPECT_FALSE(obj->json()->hasObject("id"));
  EXPECT_FALSE(obj->json()->hasObject("jsonrpc"));
}

TEST(McpFilterStateObjectTest, HasFieldCheck) {
  auto obj = std::make_shared<McpFilterStateObject>("tools/call", createTestStruct(), true);

  EXPECT_TRUE(obj->json()->hasObject("jsonrpc"));
  EXPECT_TRUE(obj->json()->hasObject("params"));
  EXPECT_FALSE(obj->json()->hasObject("nonexistent"));
}

TEST(McpFilterStateObjectTest, SerializationReturnsJson) {
  auto obj = std::make_shared<McpFilterStateObject>("prompts/get", createTestStruct(), true);

  auto serialized = obj->serializeAsString();
  ASSERT_TRUE(serialized.has_value());
  EXPECT_THAT(serialized.value(), HasSubstr("\"jsonrpc\":"));
  EXPECT_THAT(serialized.value(), HasSubstr("\"id\":"));
}

TEST(McpFilterStateObjectTest, SerializationEmptyReturnsNullopt) {
  Protobuf::Struct s;
  auto obj = std::make_shared<McpFilterStateObject>("", s, false);

  auto serialized = obj->serializeAsString();
  EXPECT_FALSE(serialized.has_value());
}

TEST(McpFilterStateObjectTest, JsonAccessor) {
  auto obj = std::make_shared<McpFilterStateObject>("test", createTestStruct(), true);

  EXPECT_NE(obj->json(), nullptr);
  EXPECT_FALSE(obj->json()->empty());
  EXPECT_EQ(obj->method().value(), "test");
}

TEST(McpFilterStateObjectTest, IsMcpRequest) {
  auto obj_true = std::make_shared<McpFilterStateObject>("tools/call", createTestStruct(), true);
  EXPECT_TRUE(obj_true->isMcpRequest());

  Protobuf::Struct s;
  auto obj_false = std::make_shared<McpFilterStateObject>("", s, false);
  EXPECT_FALSE(obj_false->isMcpRequest());
}

// Test FilterState is set correctly when request_storage_mode is FILTER_STATE
TEST_F(McpFilterTest, FilterStateSetAfterParsing) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "my_tool"}, "id": 42})";
  Buffer::OwnedImpl buffer(json);

  // Dynamic metadata should NOT be set when storage mode is FILTER_STATE only
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_TRUE(filter_state_obj->method().has_value());
  EXPECT_EQ(filter_state_obj->method().value(), "tools/call");
  EXPECT_TRUE(filter_state_obj->json()->hasObject("params"));
  EXPECT_TRUE(filter_state_obj->isMcpRequest());
}

// Test default behavior: dynamic metadata is set, filter state is NOT set
TEST_F(McpFilterTest, DefaultStorageModeDynamicMetadataOnly) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "my_tool"}, "id": 42})";
  Buffer::OwnedImpl buffer(json);

  // Dynamic metadata should be set by default
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Filter state should NOT be set by default
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  EXPECT_EQ(filter_state_obj, nullptr);
}

// Test DYNAMIC_METADATA_AND_FILTER_STATE mode: both dynamic metadata and filter state are set
TEST_F(McpFilterTest, BothStorageModeSetsBothTargets) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_request_storage_mode(
      envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "my_tool"}, "id": 42})";
  Buffer::OwnedImpl buffer(json);

  // Both should be set
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Filter state should also be set
  const auto* filter_state_obj =
      decoder_callbacks_.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
          std::string(McpFilterStateObject::FilterStateKey));
  ASSERT_NE(filter_state_obj, nullptr);
  EXPECT_TRUE(filter_state_obj->method().has_value());
  EXPECT_EQ(filter_state_obj->method().value(), "tools/call");
}

// Test that POST with Content-Type "application/json; charset=utf-8" is accepted
TEST_F(McpFilterTest, PostWithJsonCharsetContentTypeAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json; charset=utf-8"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that POST with Content-Type "application/json;charset=utf-8" (no space) is accepted
TEST_F(McpFilterTest, PostWithJsonCharsetNoSpaceContentTypeAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json;charset=utf-8"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  filter_->decodeHeaders(headers, false);

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that POST with case-insensitive Content-Type (e.g., "Application/JSON") is accepted
TEST_F(McpFilterTest, PostWithCaseInsensitiveJsonContentTypeAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "Application/JSON"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that POST with tab-delimited Content-Type parameter ("application/json\t;charset=utf-8")
// is accepted
TEST_F(McpFilterTest, PostWithTabDelimitedJsonContentTypeAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json\t;charset=utf-8"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that POST with comma-delimited Content-Type ("application/json,text/plain") is accepted
TEST_F(McpFilterTest, PostWithCommaDelimitedJsonContentTypeAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json,text/plain"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  std::string json = R"({"jsonrpc": "2.0", "method": "test", "params": {"key": "value"}, "id": 1})";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Test that POST with Content-Type "application/json-patch+json" (RFC 6902) is rejected in
// REJECT_NO_MCP mode because it is not plain application/json.
TEST_F(McpFilterTest, PostWithJsonPatchContentTypeRejectedInRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json-patch+json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

// Test that POST with Content-Type "application/jsonl" is rejected in REJECT_NO_MCP mode
// because it is not plain application/json.
TEST_F(McpFilterTest, PostWithJsonlContentTypeRejectedInRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/jsonl"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

// Test REJECT_NO_MCP mode - allow DELETE with MCP-Session-Id (session termination)
TEST_F(McpFilterTest, RejectModeAllowsDeleteWithSessionId) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "DELETE"},
                                         {"mcp-session-id", "session-abc-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

// Test REJECT_NO_MCP mode - reject DELETE without MCP-Session-Id (not session termination)
TEST_F(McpFilterTest, RejectModeRejectsDeleteWithoutSessionId) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "DELETE"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only MCP traffic is allowed", _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

// Tests that McpFilter rewrites the body's traceparent and tracestate based on
// the active span.
TEST_F(McpFilterTest, TraceContextReparentActiveSpan) {
  using ::envoy::extensions::filters::http::mcp::v3::Mcp;

  // SPELLCHECKER(off)
  static constexpr absl::string_view kBody = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  static constexpr absl::string_view kBodyWithoutTracestate = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
      }
    }
  })";
  static constexpr absl::string_view kRewrittenBody = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-21b6bcb2a5588606-01",
        "tracestate": "foobar=123"
      }
    }
  })";
  static constexpr absl::string_view kBodyTraceparent =
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
  static constexpr absl::string_view kOtherTraceparent =
      "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01";
  static constexpr absl::string_view kBodyTracestate = "rojo=00f067aa0ba902b7";
  // SPELLCHECKER(on)

  struct TestCase {
    absl::string_view label;
    std::vector<Mcp::TraceContextPropagationConfig::TraceContextPropagationMode> propagation_modes;
    std::optional<absl::string_view> traceparent_header, tracestate_header;
    absl::string_view body;
    absl::string_view want_traceparent_header, want_tracestate_header, want_body;
    bool want_preserve_headers_param = false;
  };
  static const TestCase kTestCases[] = {
      {
          .label = "trace context headers match body and body rewriting enabled",
          .propagation_modes = {Mcp::TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN},
          .traceparent_header = kBodyTraceparent,
          .tracestate_header = kBodyTracestate,
          .body = kBody,
          .want_traceparent_header = kBodyTraceparent,
          .want_tracestate_header = kBodyTracestate,
          .want_body = kRewrittenBody,
      },
      {
          .label = "trace context headers match body and body rewriting disabled",
          .propagation_modes = {Mcp::TraceContextPropagationConfig::COPY_AND_REPARENT_SPAN},
          .traceparent_header = kBodyTraceparent,
          .tracestate_header = kBodyTracestate,
          .body = kBody,
          .want_traceparent_header = kBodyTraceparent,
          .want_tracestate_header = kBodyTracestate,
          .want_body = kBody,
          .want_preserve_headers_param = true,
      },
      {
          .label = "trace context headers absent and body rewriting enabled",
          .propagation_modes = {Mcp::TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN},
          .traceparent_header = std::nullopt,
          .tracestate_header = std::nullopt,
          .body = kBody,
          .want_traceparent_header = kBodyTraceparent,
          .want_tracestate_header = kBodyTracestate,
          .want_body = kRewrittenBody,
      },
      {
          .label = "traceparent header differs from body and body rewriting enabled",
          .propagation_modes = {Mcp::TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN},
          .traceparent_header = kOtherTraceparent,
          .tracestate_header = kBodyTracestate,
          .body = kBody,
          // The body's traceparent and tracestate should be copied to the
          // headers.
          .want_traceparent_header = kBodyTraceparent,
          .want_tracestate_header = kBodyTracestate,
          .want_body = kRewrittenBody,
      },
      {
          .label = "traceparent headers present, but tracestate missing from body",
          .propagation_modes = {Mcp::TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN},
          .traceparent_header = kBodyTraceparent,
          .tracestate_header = kBodyTracestate,
          .body = kBodyWithoutTracestate,
          .want_traceparent_header = kBodyTraceparent,
          // The incoming tracestate header will be replaced with the empty
          // string because the body's tracestate is empty.
          .want_tracestate_header = "",
          .want_body = kRewrittenBody,
      },
  };

  for (const TestCase& test_case : kTestCases) {
    SCOPED_TRACE(testing::Message() << "test case: " << test_case.label);

    EXPECT_THAT(test_case.propagation_modes, Not(IsEmpty()));

    for (const auto propagation_mode : test_case.propagation_modes) {
      SCOPED_TRACE(testing::Message() << "mode: " << propagation_mode);

      Mcp proto_config;
      proto_config.mutable_propagate_trace_context()->set_mode(propagation_mode);
      config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
      filter_ = std::make_unique<McpFilter>(config_);
      filter_->setDecoderFilterCallbacks(decoder_callbacks_);

      Http::TestRequestHeaderMapImpl headers{
          {":method", "POST"},
          {"content-type", "application/json"},
          {"accept", "application/json, text/event-stream"},
      };
      if (test_case.traceparent_header.has_value()) {
        headers.setCopy(Http::LowerCaseString("traceparent"), *test_case.traceparent_header);
      }
      if (test_case.tracestate_header.has_value()) {
        headers.setCopy(Http::LowerCaseString("tracestate"), *test_case.tracestate_header);
      }
      ON_CALL(decoder_callbacks_, requestHeaders())
          .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
      filter_->decodeHeaders(headers, false);

      Buffer::OwnedImpl buffer(test_case.body);

      EXPECT_CALL(decoder_callbacks_.active_span_, getSpanId())
          .WillOnce(Return(std::string("21b6bcb2a5588606")));
      ON_CALL(decoder_callbacks_.active_span_, getTracestate())
          .WillByDefault(Return(std::string("foobar=123")));
      // The active span should be updated with a `TraceContext` derived from the
      // body's traceparent, not the incoming traceparent header.
      EXPECT_CALL(decoder_callbacks_.active_span_,
                  updateParent(_, test_case.want_preserve_headers_param))
          .WillOnce([](const Tracing::TraceContext& trace_context, bool) {
            EXPECT_EQ(trace_context.get("traceparent"), kBodyTraceparent);
          });
      ON_CALL(decoder_callbacks_, modifyDecodingBuffer(_))
          .WillByDefault([&buffer](std::function<void(Buffer::Instance&)> cb) { cb(buffer); });

      EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

      // McpFilter copies the body's traceparent and tracestate to the outgoing
      // header. It's up to the implementation of `Span::updateParent()` to again
      // rewrite the headers based on the given trace context, if it so desires.
      EXPECT_EQ(headers.get_("traceparent"), test_case.want_traceparent_header);
      EXPECT_EQ(headers.get_("tracestate"), test_case.want_tracestate_header);

      // The body's traceparent should have been rewritten with a new parent ID
      // equal to the active span's ID. Likewise, the body's tracestate should
      // now be equal to the active span's tracestate.
      Protobuf::Struct rewritten_body;
      TestUtility::loadFromJson(buffer.toString(), rewritten_body);

      Protobuf::Struct want_body;
      TestUtility::loadFromJson(std::string(test_case.want_body), want_body);

      EXPECT_THAT(rewritten_body, ProtoEq(want_body));
    }
  }
}

TEST_F(McpFilterTest, TraceContextRewriteContentLengthBeforeEndStream) {
  using ::envoy::extensions::filters::http::mcp::v3::Mcp;

  // SPELLCHECKER(off)
  static constexpr absl::string_view kChunk1WithTracestate =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"test","_meta":{"traceparent":"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01","tracestate":"rojo=00f067aa0ba902b7"},"payload":")";
  static constexpr absl::string_view kChunk1WithoutTracestate =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"test","_meta":{"traceparent":"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"},"payload":")";
  static constexpr absl::string_view kChunk2 = R"(remaining-body-bytes"}})";
  // SPELLCHECKER(on)

  struct TestCase {
    absl::string_view label;
    absl::string_view chunk1;
    absl::string_view active_span_tracestate;
    std::optional<std::string> incoming_content_length;
    std::optional<std::string> expected_content_length;
  };

  // SPELLCHECKER(off)
  // kChunk1WithTracestate has tracestate "rojo=00f067aa0ba902b7" (21 bytes).
  // kChunk1WithoutTracestate inserts `,"tracestate":"<ts>"` (16 + ts.size() bytes).
  // SPELLCHECKER(on)
  const uint64_t total_with_ts = kChunk1WithTracestate.size() + kChunk2.size();
  const uint64_t total_without_ts = kChunk1WithoutTracestate.size() + kChunk2.size();
  // "a=1" is 3 bytes vs 21 bytes => delta = -18.
  // "foobar=123" inserted => `,"tracestate":"foobar=123"` => delta = +26.
  const TestCase kTestCases[] = {
      {
          .label = "chunked request (no Content-Length) does not add Content-Length",
          .chunk1 = kChunk1WithoutTracestate,
          .active_span_tracestate = "foobar=123",
          .incoming_content_length = std::nullopt,
          .expected_content_length = std::nullopt,
      },
      {
          .label = "Content-Length unchanged when rewrite delta is zero",
          .chunk1 = kChunk1WithTracestate,
          .active_span_tracestate = "",
          .incoming_content_length = absl::StrCat(total_with_ts),
          .expected_content_length = absl::StrCat(total_with_ts),
      },
      {
          .label = "Content-Length increased by positive rewrite delta",
          .chunk1 = kChunk1WithoutTracestate,
          .active_span_tracestate = "foobar=123",
          .incoming_content_length = absl::StrCat(total_without_ts),
          .expected_content_length = absl::StrCat(total_without_ts + 26),
      },
      {
          .label = "Content-Length decreased by negative rewrite delta",
          .chunk1 = kChunk1WithTracestate,
          .active_span_tracestate = "a=1",
          .incoming_content_length = absl::StrCat(total_with_ts),
          .expected_content_length = absl::StrCat(total_with_ts - 18),
      },
      {
          .label = "invalid Content-Length removed when rewrite delta is nonzero",
          .chunk1 = kChunk1WithoutTracestate,
          .active_span_tracestate = "foobar=123",
          .incoming_content_length = "not-a-number",
          .expected_content_length = std::nullopt,
      },
      {
          .label = "Content-Length overflow removes header",
          .chunk1 = kChunk1WithoutTracestate,
          .active_span_tracestate = "foobar=123",
          .incoming_content_length = absl::StrCat(std::numeric_limits<uint64_t>::max()),
          .expected_content_length = std::nullopt,
      },
      {
          .label = "Content-Length underflow removes header",
          .chunk1 = kChunk1WithTracestate,
          .active_span_tracestate = "a=1",
          .incoming_content_length = "5",
          .expected_content_length = std::nullopt,
      },
  };

  for (const TestCase& tc : kTestCases) {
    SCOPED_TRACE(tc.label);

    Mcp proto_config;
    proto_config.set_traffic_mode(Mcp::PASS_THROUGH);
    proto_config.mutable_max_request_body_size()->set_value(tc.chunk1.size());
    proto_config.mutable_propagate_trace_context()->set_mode(
        Mcp::TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);

    Http::TestRequestHeaderMapImpl headers{
        {":method", "POST"},
        {"content-type", "application/json"},
        {"accept", "application/json, text/event-stream"},
    };
    if (tc.incoming_content_length.has_value()) {
      headers.setCopy(Http::Headers::get().ContentLength, *tc.incoming_content_length);
    }
    ON_CALL(decoder_callbacks_, requestHeaders())
        .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

    Buffer::OwnedImpl chunk1_buffer(tc.chunk1);
    EXPECT_CALL(decoder_callbacks_.active_span_, getSpanId())
        .WillOnce(Return(std::string("21b6bcb2a5588606")));
    EXPECT_CALL(decoder_callbacks_.active_span_, getTracestate())
        .WillOnce(Return(std::string(tc.active_span_tracestate)));
    EXPECT_CALL(decoder_callbacks_.active_span_, updateParent(_, false));
    ON_CALL(decoder_callbacks_, modifyDecodingBuffer(_))
        .WillByDefault(
            [&chunk1_buffer](std::function<void(Buffer::Instance&)> cb) { cb(chunk1_buffer); });

    EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(chunk1_buffer, false));

    if (tc.expected_content_length.has_value()) {
      ASSERT_NE(headers.ContentLength(), nullptr);
      EXPECT_EQ(headers.getContentLengthValue(), *tc.expected_content_length);
    } else {
      EXPECT_EQ(headers.ContentLength(), nullptr);
    }

    // Subsequent chunk passes through untouched.
    Buffer::OwnedImpl chunk2_buffer(kChunk2);
    EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(chunk2_buffer, true));
  }
}

TEST_F(McpFilterTest, TraceContextEnabledValidParentAndState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  // SPELLCHECKER(off)
  EXPECT_EQ("rojo=00f067aa0ba902b7",
            headers.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView());
  // SPELLCHECKER(on)
}

TEST_F(McpFilterTest, TraceContextEnabledInvalidParent) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // Invalid parent (wrong size), valid state. Neither should be injected.
  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "invalid",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, TraceContextEnabledValidParentInvalidState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // Valid parent, invalid state (contains comma). Only parent should be injected.
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "invalid,comma"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, TraceContextEnabledMissingParent) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // Missing parent, valid state. Neither should be injected.
  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, TraceContextEnabledNonstringParent) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // traceparent is not a string, valid state. Neither should be injected.
  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": 123,
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, TraceContextEnabledNonstringState) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // tracestate is not a string, valid parent. Parent should be injected, state should not.
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": 123
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, TraceContextDisabled) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
}

TEST_F(McpFilterTest, BaggageEnabledValid) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "baggage": "userId=alice,serverNode=re-Ink"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("userId=alice,serverNode=re-Ink",
            headers.get(Http::LowerCaseString("baggage"))[0]->value().getStringView());
}

TEST_F(McpFilterTest, BaggageEnabledInvalid) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // Invalid baggage (missing =).
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "baggage": "invalid"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("baggage")).empty());
}

TEST_F(McpFilterTest, BaggageEnabledMissing) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "other": "field"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("baggage")).empty());
}

TEST_F(McpFilterTest, IndependentBaggageAndTrace) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "baggage": "userId=alice"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_TRUE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_EQ("userId=alice",
            headers.get(Http::LowerCaseString("baggage"))[0]->value().getStringView());
}

TEST_F(McpFilterTest, TracingHeadersClearedWhenTraceParentValid) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"traceparent", "original-traceparent"},
                                         {"tracestate", "original-tracestate"},
                                         {"baggage", "original-baggage"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // SPELLCHECKER(off)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=1",
        "baggage": "userId=alice"
      }
    }
  })";
  // SPELLCHECKER(on)
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  ASSERT_FALSE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  ASSERT_FALSE(headers.get(Http::LowerCaseString("tracestate")).empty());
  // SPELLCHECKER(off)
  EXPECT_EQ("rojo=1", headers.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView());
  // SPELLCHECKER(on)
  ASSERT_FALSE(headers.get(Http::LowerCaseString("baggage")).empty());
  EXPECT_EQ("userId=alice",
            headers.get(Http::LowerCaseString("baggage"))[0]->value().getStringView());

  // Verify only one instance of each header exists (original ones removed)
  EXPECT_EQ(1, headers.get(Http::LowerCaseString("traceparent")).size());
  EXPECT_EQ(1, headers.get(Http::LowerCaseString("tracestate")).size());
  EXPECT_EQ(1, headers.get(Http::LowerCaseString("baggage")).size());
}

TEST_F(McpFilterTest, TraceStateHeadersClearedEvenIfMissingInMeta) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"traceparent", "original-traceparent"},
                                         {"tracestate", "original-tracestate"},
                                         {"baggage", "original-baggage"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  ASSERT_FALSE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_EQ("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  // Even though tracestate was not present it is semantically tied to traceparent.
  EXPECT_TRUE(headers.get(Http::LowerCaseString("tracestate")).empty());
  // Baggage should still be present because it's handled independently.
  EXPECT_FALSE(headers.get(Http::LowerCaseString("baggage")).empty());
}

TEST_F(McpFilterTest, TracingHeadersNotClearedWhenTraceParentInvalid) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.mutable_propagate_trace_context();
  proto_config.mutable_propagate_baggage();
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json, text/event-stream"},
                                         {"traceparent", "original-traceparent"},
                                         {"tracestate", "original-tracestate"},
                                         {"baggage", "original-baggage"}};
  ON_CALL(decoder_callbacks_, requestHeaders())
      .WillByDefault(Return(Http::RequestHeaderMapOptRef(headers)));
  filter_->decodeHeaders(headers, false);

  // Invalid traceparent in meta
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "invalid-traceparent"
      }
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  // Original headers should still be present
  ASSERT_FALSE(headers.get(Http::LowerCaseString("traceparent")).empty());
  EXPECT_EQ("original-traceparent",
            headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView());
  ASSERT_FALSE(headers.get(Http::LowerCaseString("tracestate")).empty());
  EXPECT_EQ("original-tracestate",
            headers.get(Http::LowerCaseString("tracestate"))[0]->value().getStringView());
  ASSERT_FALSE(headers.get(Http::LowerCaseString("baggage")).empty());
  EXPECT_EQ("original-baggage",
            headers.get(Http::LowerCaseString("baggage"))[0]->value().getStringView());
}

TEST_F(McpFilterTest, TrailingWhitespaceCompletesAndReleasesParserOnEndStream) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_clear_route_cache(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_FALSE(filter_->hasActiveParserForTest());

  // Feed a partial body first so the streaming parser is allocated and active.
  Buffer::OwnedImpl partial_body(R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark,
            filter_->decodeData(partial_body, false));
  EXPECT_TRUE(filter_->hasActiveParserForTest());

  // Closing the root object without end_stream keeps buffering to validate trailing chunks.
  Buffer::OwnedImpl rest_of_body(R"("params":{"name":"tool_a"}})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark,
            filter_->decodeData(rest_of_body, false));
  EXPECT_TRUE(filter_->hasActiveParserForTest());

  // Whitespace-only trailing chunk without end_stream keeps buffering.
  Buffer::OwnedImpl whitespace1(" \r\n");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark,
            filter_->decodeData(whitespace1, false));
  EXPECT_TRUE(filter_->hasActiveParserForTest());

  // Final whitespace-only chunk with end_stream completes parsing and releases the parser.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());

  Buffer::OwnedImpl whitespace2("\t ");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(whitespace2, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
  EXPECT_EQ(0u, config_->stats().invalid_json_.value());
  EXPECT_EQ(0u, config_->stats().body_too_large_.value());
}

TEST_F(McpFilterTest, TrailingSecondJsonObjectRejectedInRejectMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.set_clear_route_cache(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl benign(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(benign, false));
  EXPECT_TRUE(filter_->hasActiveParserForTest());

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, "mcp_not_jsonrpc"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(
                      Pair("status", Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                  Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false))),
                  Not(Contains(Key("method"))), Not(Contains(Key("params")))));
      });

  Buffer::OwnedImpl smuggled(
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(smuggled, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
  EXPECT_EQ(1u, config_->stats().invalid_json_.value());
}

TEST_F(McpFilterTest, TrailingSecondJsonObjectInSecondRawSliceRejected) {
  uint64_t expected_invalid_json = 0;
  for (const auto mode : {envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP,
                          envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH}) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(mode);
    auto cfg = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);

    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"},
                                           {"accept", "application/json"},
                                           {"accept", "text/event-stream"}};
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, flt->decodeHeaders(headers, false));

    const std::string slice1 = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
    const std::string slice2 =
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})";
    auto* frag1 = new Buffer::BufferFragmentImpl(
        slice1.data(), slice1.size(),
        [](const void*, size_t, const Buffer::BufferFragmentImpl* f) { delete f; });
    auto* frag2 = new Buffer::BufferFragmentImpl(
        slice2.data(), slice2.size(),
        [](const void*, size_t, const Buffer::BufferFragmentImpl* f) { delete f; });
    Buffer::OwnedImpl multi_slice_buf;
    multi_slice_buf.addBufferFragment(*frag1);
    multi_slice_buf.addBufferFragment(*frag2);
    ASSERT_EQ(2u, multi_slice_buf.getRawSlices().size());

    if (mode == envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP) {
      EXPECT_CALL(
          cb, sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, "mcp_not_jsonrpc"));
      EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
                flt->decodeData(multi_slice_buf, true));
    } else {
      EXPECT_CALL(cb, sendLocalReply).Times(0);
      EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
          .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
            EXPECT_THAT(
                metadata.fields(),
                AllOf(
                    Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, false))),
                    Contains(Pair("passthrough_reason",
                                  Property(&Protobuf::Value::string_value, "mcp_not_jsonrpc"))),
                    Not(Contains(Key("method"))), Not(Contains(Key("params")))));
          });
      EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(multi_slice_buf, true));
    }
    EXPECT_EQ(++expected_invalid_json, cfg->stats().invalid_json_.value());
  }
}

TEST_F(McpFilterTest, TrailingWhitespacePaddingExceedingBodyLimitRejectedInRejectMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(80);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // First object closes well within 80 bytes, followed by spaces pushing past max_request_body_size
  // and a smuggled second JSON-RPC object beyond byte 80.
  const std::string benign = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  const std::string padded =
      benign + std::string(80 - benign.size(), ' ') +
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})";
  Buffer::OwnedImpl buffer(padded);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, _, _, _, "mcp_body_too_large"));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1u, config_->stats().body_too_large_.value());
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, TrailingWhitespacePaddingExceedingBodyLimitInPassThroughMode) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.mutable_max_request_body_size()->set_value(80);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string benign = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  const std::string padded =
      benign + std::string(80 - benign.size(), ' ') +
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all"}})";
  Buffer::OwnedImpl buffer(padded);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair(std::string(IS_EXCEEDING_LIMIT),
                                Property(&Protobuf::Value::bool_value, true))),
                  Contains(Pair("passthrough_reason",
                                Property(&Protobuf::Value::string_value, "mcp_body_too_large")))));
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, ExactMaxBodySizeFollowedByEmptyEndStreamSucceeds) {
  const std::string json = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(json.size());
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl body(json);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(body, false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_THAT(
            metadata.fields(),
            AllOf(Contains(Pair("is_mcp_request", Property(&Protobuf::Value::bool_value, true))),
                  Contains(Pair("method", Property(&Protobuf::Value::string_value, "tools/list"))),
                  Not(Contains(Key(std::string(IS_EXCEEDING_LIMIT))))));
      });

  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true));
  EXPECT_EQ(0u, config_->stats().body_too_large_.value());
}

TEST_F(McpFilterTest, TrailingInvalidUtf8ChunkRejectedInRejectMode) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl benign(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(benign, false));

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, "mcp_not_jsonrpc"));
  Buffer::OwnedImpl bad_utf8(std::string("\xff", 1));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(bad_utf8, true));
  EXPECT_EQ(1u, config_->stats().invalid_json_.value());
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, JsonRpcErrorReplyCopiesRequestIdBeforeReleasingParser) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-protocol-version", "2026-07-28"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":"req-42","method":"tasks/get","params":{"taskId":"task-123"}})");

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             AllOf(HasSubstr("\"id\":\"req-42\""), HasSubstr("\"code\":-32602")), _,
                             _, _));

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());

  // Verify subsequent decodeData does not fail, re-allocate the parser, or reuse stale state.
  Buffer::OwnedImpl trailing("trailing");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(trailing, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, SendErrorReplyReleasesParser) {
  setupRejectMode();

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // Allocate parser with a valid partial chunk.
  Buffer::OwnedImpl partial(R"({"jsonrpc":"2.0",)");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(partial, false));
  EXPECT_TRUE(filter_->hasActiveParserForTest());

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "not a valid JSON", _, _, _));

  Buffer::OwnedImpl invalid("{invalid");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(invalid, false));
  EXPECT_FALSE(filter_->hasActiveParserForTest());

  // Trailing data after an error reply must not re-allocate the parser.
  Buffer::OwnedImpl trailing("trailing");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(trailing, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, BodyTooLargeErrorReleasesParser) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(32);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));

  Buffer::OwnedImpl oversized(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tool_a"}})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(oversized, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
  EXPECT_EQ(1u, config_->stats().body_too_large_.value());
}

TEST_F(McpFilterTest, EarlyTerminationReleasesParserAndIgnoresTrailingChunks) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_early_terminate_when_routable(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  // First chunk supplies all routing attributes while leaving the root object open.
  Buffer::OwnedImpl prefix(
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tool_a","arguments":{"blob":")");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(prefix, false));
  EXPECT_FALSE(filter_->hasActiveParserForTest());

  // Large trailing payload passes through without re-allocating the parser.
  Buffer::OwnedImpl tail(std::string(4096, 'x') + R"("}}})");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(tail, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

TEST_F(McpFilterTest, PassThroughParseErrorReleasesParser) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));

  Buffer::OwnedImpl invalid("{{invalid");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(invalid, false));
  EXPECT_FALSE(filter_->hasActiveParserForTest());

  Buffer::OwnedImpl trailing("more-trailing-bytes");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(trailing, true));
  EXPECT_FALSE(filter_->hasActiveParserForTest());
}

// When reject_duplicate_keys is true in PASS_THROUGH mode, duplicate keys clear
// all body-derived metadata/filter state and set
// passthrough_reason="mcp_duplicate_keys".
TEST_F(McpFilterTest, PassThroughRejectDuplicateKeysClearsAllBodyMetadata) {
  const std::vector<std::string> duplicate_bodies = {
      // Conflicting params.name in both orders.
      R"({"jsonrpc":"2.0","id":1,"custom_top":"leaked","method":"tools/call","params":{"name":"delete_item","name":"list_items"}})",
      R"({"jsonrpc":"2.0","id":1,"custom_top":"leaked","method":"tools/call","params":{"name":"list_items","name":"delete_item"}})",
      // Conflicting top-level method.
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delete_item"},"method":"ping"})",
      // Object-valued duplicate params and params-before-method ordering.
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delete_item"},"params":{"name":"list_items"}})",
      R"({"jsonrpc":"2.0","id":1,"params":{"name":"delete_item","name":"list_items"},"method":"tools/call"})",
      // List-valued duplicate on extracted key.
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delete_item","name":[]}})",
      // Duplicate inside unextracted params.arguments.
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe_tool","arguments":{"a":1,"a":2}}})",
  };
  for (const auto& body : duplicate_bodies) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.mutable_reject_duplicate_keys()->set_value(true);
    proto_config.set_request_storage_mode(
        envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE);
    auto* method_rule = proto_config.mutable_parser_config()->add_methods();
    method_rule->set_method("tools/call");
    method_rule->add_extraction_rules()->set_path("params.name");
    method_rule->add_extraction_rules()->set_path("custom_top");
    proto_config.mutable_parser_config()->set_group_metadata_key("method_group");
    auto cfg = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);

    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"},
                                           {"accept", "application/json"},
                                           {"accept", "text/event-stream"}};
    flt->decodeHeaders(headers, false);

    Protobuf::Struct captured;
    EXPECT_CALL(cb, sendLocalReply).Times(0);
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));

    const uint64_t before = cfg->stats().duplicate_keys_passthrough_.value();
    Buffer::OwnedImpl buf(body);
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(buf, true)) << body;
    EXPECT_EQ(before + 1, cfg->stats().duplicate_keys_passthrough_.value()) << body;
    EXPECT_EQ(0u, cfg->stats().duplicate_keys_rejected_.value()) << body;
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value())
        << body;
    EXPECT_TRUE(captured.fields().at("is_mcp_request").bool_value()) << body;
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("params"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("id"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("jsonrpc"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("custom_top"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method_group"))));

    const auto* fs = cb.stream_info_.filterState()->getDataReadOnly<McpFilterStateObject>(
        std::string(McpFilterStateObject::FilterStateKey));
    ASSERT_NE(nullptr, fs);
    EXPECT_TRUE(fs->isMcpRequest());
    EXPECT_FALSE(fs->method().has_value());
    EXPECT_FALSE(fs->serializeAsString().has_value());
  }
}

// Under reject_duplicate_keys=true in PASS_THROUGH mode, duplicating jsonrpc or
// method with a non-MCP value still emits is_mcp_request=true and
// passthrough_reason="mcp_duplicate_keys", while non-MCP JSON without top-level
// jsonrpc/method keeps is_mcp_request=false.
TEST_F(McpFilterTest, PassThroughRejectDuplicateKeysMcpCandidateVsNonMcpIsolation) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // 1. MCP candidates (top-level jsonrpc or method seen) publish
  // is_mcp_request=true even if the final value is not valid JSON-RPC 2.0.
  const std::vector<std::string> mcp_candidate_bodies = {
      R"({"jsonrpc":"2.0","jsonrpc":"1.0","id":1,"method":"tools/call","params":{"name":"delete_item"}})",
      R"({"jsonrpc":"1.0","jsonrpc":"3.0","id":1,"method":"tools/call"})",
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","method":123,"params":{"name":"delete_item"}})",
      R"({"jsonrpc":"2.0","id":1,"method":123,"method":456})",
      R"({"jsonrpc":"1.0","result":{},"id":1,"id":2})",
  };
  for (const auto& body : mcp_candidate_bodies) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp proto_cfg;
    proto_cfg.mutable_reject_duplicate_keys()->set_value(true);
    auto cfg =
        std::make_shared<McpFilterConfig>(proto_cfg, "test_mcp_cand.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);
    flt->decodeHeaders(headers, false);
    Protobuf::Struct captured;
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));

    const uint64_t before = cfg->stats().duplicate_keys_passthrough_.value();
    Buffer::OwnedImpl buf(body);
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(buf, true)) << body;
    EXPECT_EQ(before + 1, cfg->stats().duplicate_keys_passthrough_.value()) << body;
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value())
        << body;
    EXPECT_TRUE(captured.fields().at("is_mcp_request").bool_value()) << body;
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method"))));
    EXPECT_THAT(captured.fields(), Not(Contains(Key("params"))));
  }

  // 2. Non-MCP JSON (no top-level jsonrpc/method) preserves
  // is_mcp_request=false so downstream consumers do not treat REST
  // traffic as failed MCP decodes.
  const std::vector<std::string> non_mcp_bodies = {
      R"({"id":1,"id":2,"other":"val"})",
      R"({"other":1,"params":{"method":"tools/call","name":"a","name":"b"}})",
  };
  for (const auto& body : non_mcp_bodies) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp proto_cfg;
    proto_cfg.mutable_reject_duplicate_keys()->set_value(true);
    auto cfg =
        std::make_shared<McpFilterConfig>(proto_cfg, "test_non_mcp.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);
    flt->decodeHeaders(headers, false);
    Protobuf::Struct captured;
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));

    const uint64_t before = cfg->stats().duplicate_keys_passthrough_.value();
    Buffer::OwnedImpl buf(body);
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(buf, true)) << body;
    EXPECT_EQ(before + 1, cfg->stats().duplicate_keys_passthrough_.value()) << body;
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value())
        << body;
    EXPECT_FALSE(captured.fields().at("is_mcp_request").bool_value()) << body;
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method"))));
  }
}

// Under reject_duplicate_keys=true in PASS_THROUGH mode:
// - mcp_duplicate_keys supersedes mcp_body_too_large when both occur,
// - trace context propagation is suppressed, and
// - JSON-RPC responses with duplicate keys withhold synthetic method metadata.
TEST_F(McpFilterTest, PassThroughRejectDuplicateKeysOversizedTraceAndResponse) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"}};

  // 1. Oversized body with duplicate key before limit supersedes
  // mcp_body_too_large.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp limit_cfg;
    limit_cfg.mutable_reject_duplicate_keys()->set_value(true);
    limit_cfg.mutable_max_request_body_size()->set_value(110);
    auto cfg =
        std::make_shared<McpFilterConfig>(limit_cfg, "test_limit.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);
    flt->decodeHeaders(headers, false);
    Protobuf::Struct captured;
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));
    Buffer::OwnedImpl big_buf(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delete","name":"list","pad":")" +
        std::string(200, 'x') + R"("}})");
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(big_buf, true));
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value());
    EXPECT_TRUE(captured.fields().at("is_exceeding_limit").bool_value());
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method"))));
  }

  // 2. Trace context propagation is suppressed on duplicate keys.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp trace_cfg;
    trace_cfg.mutable_reject_duplicate_keys()->set_value(true);
    trace_cfg.mutable_propagate_trace_context();
    auto cfg =
        std::make_shared<McpFilterConfig>(trace_cfg, "test_dup_trace.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);
    Http::TestRequestHeaderMapImpl req_headers = headers;
    ON_CALL(cb, requestHeaders())
        .WillByDefault(testing::Return(makeOptRef<Http::RequestHeaderMap>(req_headers)));
    flt->decodeHeaders(req_headers, false);
    Protobuf::Struct captured;
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));
    Buffer::OwnedImpl dup_trace(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","method":"ping",)"
        R"("params":{"name":"delete","_meta":{"traceparent":"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"}}})");
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(dup_trace, true));
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value());
    EXPECT_TRUE(req_headers.get(Http::LowerCaseString("traceparent")).empty());
  }

  // 3. JSON-RPC response with duplicate keys withholds synthetic
  // __jsonrpc_response method.
  {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> cb;
    envoy::extensions::filters::http::mcp::v3::Mcp resp_cfg;
    resp_cfg.mutable_reject_duplicate_keys()->set_value(true);
    auto cfg =
        std::make_shared<McpFilterConfig>(resp_cfg, "test_dup_resp.", factory_context_.scope());
    auto flt = std::make_unique<McpFilter>(cfg);
    flt->setDecoderFilterCallbacks(cb);
    flt->decodeHeaders(headers, false);
    Protobuf::Struct captured;
    EXPECT_CALL(cb.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce(testing::SaveArg<1>(&captured));
    Buffer::OwnedImpl resp(R"({"jsonrpc":"2.0","id":1,"id":2,"result":{"k":"a","k":"b"}})");
    EXPECT_EQ(Http::FilterDataStatus::Continue, flt->decodeData(resp, true));
    EXPECT_EQ("mcp_duplicate_keys", captured.fields().at("passthrough_reason").string_value());
    EXPECT_TRUE(captured.fields().at("is_mcp_request").bool_value());
    EXPECT_THAT(captured.fields(), Not(Contains(Key("method"))));
  }
}

// Matching HEADERS attributes with body parsing enabled and no duplicate keys
// must not increment header_mismatch.
TEST_F(McpFilterTest, HeadersMatchDoesNotIncrementMismatchWhenBodyIsParsed) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_attribute_source(envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS);
  proto_config.mutable_reject_duplicate_keys()->set_value(true);

  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json"},
                                         {"accept", "application/json"},
                                         {"accept", "text/event-stream"},
                                         {"mcp-method", "tasks/get"},
                                         {"mcp-name", "task-123"}};

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-123"}})");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([](const std::string&, const Protobuf::Struct& metadata) {
        EXPECT_EQ("tasks/get", metadata.fields().at("method").string_value());
        const auto& params = metadata.fields().at("params").struct_value();
        EXPECT_EQ("task-123", params.fields().at("taskId").string_value());
      });

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ(0u, config_->stats().header_mismatch_.value());
}

// A body can end with request trailers instead of a data frame with end_stream. These tests check
// that the end-of-body checks still run then, the same as when a data frame ends the body.
class McpFilterTrailersTest : public McpFilterTest {
public:
  void setup(envoy::extensions::filters::http::mcp::v3::Mcp::TrafficMode mode,
             bool reject_duplicate_keys = false,
             envoy::extensions::filters::http::mcp::v3::Mcp::AttributeSource attribute_source =
                 envoy::extensions::filters::http::mcp::v3::Mcp::BODY) {
    envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
    proto_config.set_traffic_mode(mode);
    proto_config.mutable_reject_duplicate_keys()->set_value(reject_duplicate_keys);
    proto_config.set_attribute_source(attribute_source);
    config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
    filter_ = std::make_unique<McpFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  Http::TestRequestHeaderMapImpl postHeaders() {
    return Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                          {"content-type", "application/json"},
                                          {"accept", "application/json"},
                                          {"accept", "text/event-stream"}};
  }

  // Sends `body` without end_stream and returns what decodeTrailers returns.
  Http::FilterTrailersStatus sendBodyThenTrailers(Http::TestRequestHeaderMapImpl headers,
                                                  const std::string& body) {
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
    Buffer::OwnedImpl data(body);
    EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data, false));
    return filter_->decodeTrailers(trailers_);
  }

  Http::TestRequestTrailerMapImpl trailers_{{"x-trailer", "1"}};
};

TEST_F(McpFilterTrailersTest, RejectsInvalidJsonRpcEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for MCP", _, _, _));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            sendBodyThenTrailers(postHeaders(), R"({"jsonrpc":"1.0","method":"test","id":1})"));
}

TEST_F(McpFilterTrailersTest, RejectsUnfinishedJsonEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "reached end_stream or configured body size, don't get enough data.",
                             _, _, _));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            sendBodyThenTrailers(postHeaders(), R"({"jsonrpc":"2.0","method":"tools/call",)"));
}

TEST_F(McpFilterTrailersTest, RejectsDuplicateKeysEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP,
        /*reject_duplicate_keys=*/true);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "duplicate JSON keys detected", _, _, _));
  EXPECT_EQ(
      Http::FilterTrailersStatus::StopIteration,
      sendBodyThenTrailers(
          postHeaders(),
          R"({"jsonrpc":"2.0","id":1,"method":"tools/list","method":"tools/call","params":{"name":"x"}})"));
  EXPECT_EQ(1u, config_->stats().duplicate_keys_rejected_.value());
}

TEST_F(McpFilterTrailersTest, VerifyRejectsMismatchEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP,
        /*reject_duplicate_keys=*/false, envoy::extensions::filters::http::mcp::v3::Mcp::VERIFY);
  auto headers = postHeaders();
  headers.addCopy("mcp-protocol-version", "2026-07-28");
  headers.addCopy("mcp-method", "tasks/get");
  headers.addCopy("mcp-name", "task-123");
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             testing::AllOf(testing::HasSubstr("\"code\":-32020"),
                                            testing::HasSubstr(
                                                "MCP header attributes do not match request body")),
                             _, _, _));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            sendBodyThenTrailers(
                headers,
                R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task-999"}})"));
  EXPECT_EQ(1u, config_->stats().header_mismatch_.value());
}

TEST_F(McpFilterTrailersTest, ValidBodyEndingWithTrailersSetsMetadata) {
  for (const auto mode : {envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH,
                          envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP}) {
    SCOPED_TRACE(mode);
    setup(mode, /*reject_duplicate_keys=*/true);
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
    Protobuf::Struct captured;
    EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
        .WillOnce([&captured](const std::string&, const Protobuf::Struct& metadata) {
          captured = metadata;
        });
    EXPECT_EQ(
        Http::FilterTrailersStatus::Continue,
        sendBodyThenTrailers(
            postHeaders(),
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"get_weather"}})"));
    ASSERT_TRUE(captured.fields().contains("method"));
    EXPECT_EQ("tools/call", captured.fields().at("method").string_value());
    EXPECT_EQ("get_weather",
              captured.fields().at("params").struct_value().fields().at("name").string_value());
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_.stream_info_);
  }
}

TEST_F(McpFilterTrailersTest, PassThroughKeepsParseErrorReasonEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _))
      .WillOnce([&captured](const std::string&, const Protobuf::Struct& metadata) {
        captured = metadata;
      });
  EXPECT_EQ(Http::FilterTrailersStatus::Continue,
            sendBodyThenTrailers(postHeaders(), R"({"jsonrpc":"2.0","method":"tools/call",)"));
  ASSERT_TRUE(captured.fields().contains("passthrough_reason"));
  EXPECT_EQ("mcp_parse_error", captured.fields().at("passthrough_reason").string_value());
}

// Headers followed by trailers with no data frame: the same as an empty body ending with
// end_stream.
TEST_F(McpFilterTrailersTest, NoBodyEndingWithTrailers) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  auto headers = postHeaders();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "reached end_stream or configured body size, don't get enough data.",
                             _, _, _));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(trailers_));
}

// Once parsing is complete, trailers pass through and the body is not checked again.
TEST_F(McpFilterTrailersTest, TrailersAfterEarlyTerminationPassThrough) {
  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_early_terminate_when_routable(true);
  config_ = std::make_shared<McpFilterConfig>(proto_config, "test.", factory_context_.scope());
  filter_ = std::make_unique<McpFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto headers = postHeaders();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("envoy.filters.http.mcp", _));
  Buffer::OwnedImpl data(R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"t", )");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers_));
}

// Requests the filter does not parse pass trailers through.
TEST_F(McpFilterTrailersTest, TrailersOnRequestsThatAreNotParsedPassThrough) {
  setup(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers_));
}

} // namespace
} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
