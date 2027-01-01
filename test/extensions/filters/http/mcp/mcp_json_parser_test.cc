#include <string>

#include "source/common/memory/stats.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/mcp/mcp_json_parser.h"

#include "test/test_common/status_utility.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::testing::Contains;
using ::testing::DoubleEq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Pointee;
using ::testing::UnorderedElementsAre;
using namespace Filters::Common::Mcp::McpConstants;

class McpJsonParserTest : public testing::Test {
protected:
  void SetUp() override {
    config_ = McpParserConfig::createDefault();
    parser_ = std::make_unique<McpJsonParser>(config_);
  }

  void parseJson(const std::string& json) {
    auto status = parser_->parse(json);
    EXPECT_OK(status);
  }

  McpParserConfig config_;
  std::unique_ptr<McpJsonParser> parser_;
};

TEST_F(McpJsonParserTest, MetaFieldWithDotInKey) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "tool",
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28"
      }
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* meta = parser_->getNestedValue("params._meta");
  EXPECT_THAT(meta, Pointee(IsStructValueStruct(UnorderedElementsAre(
                        IsStructString("io.modelcontextprotocol/protocolVersion", "2026-07-28")))));
}

TEST_F(McpJsonParserTest, DottedObjectKeyFollowedBySiblingField) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "config.json": {"foo": "bar"},
      "name": "my_tool"
    }
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->hasAllRequiredFields());
  EXPECT_THAT(parser_->getNestedValue("params.name"), Pointee(IsStructValueString("my_tool")));
}

TEST_F(McpJsonParserTest, DottedObjectKeyFollowedByMultipleSiblingFields) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "config.json": {"nested.key": {"foo": "bar"}},
      "name": "my_tool",
      "_meta": {"trace_id": "t1"}
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->hasAllRequiredFields());

  // Only the configured fields are extracted; nothing from the dotted object leaks into params.
  EXPECT_THAT(
      parser_->getNestedValue("params"),
      Pointee(IsStructValueStruct(UnorderedElementsAre(
          IsStructString("name", "my_tool"),
          IsStructStruct("_meta", UnorderedElementsAre(IsStructString("trace_id", "t1")))))));
  EXPECT_THAT(parser_->metadata().fields(), Contains(IsStructNumber("id", 1)));
}

TEST_F(McpJsonParserTest, DottedObjectArgumentKeepsNameAndMetaExtractable) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "arguments": {
        "config.json": {
          "foo": "bar"
        }
      },
      "name": "my_tool",
      "_meta": {
        "io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}
      }
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->hasAllRequiredFields());

  EXPECT_THAT(parser_->getNestedValue("params.name"), Pointee(IsStructValueString("my_tool")));
  EXPECT_THAT(parser_->getNestedValue("params._meta"),
              Pointee(IsStructValueStruct(UnorderedElementsAre(
                  IsStructString("io.modelcontextprotocol/protocolVersion", "2026-07-28"),
                  IsStructStruct("io.modelcontextprotocol/clientCapabilities", IsEmpty())))));
  EXPECT_EQ(parser_->getNestedValue("params.arguments"), nullptr);
  EXPECT_THAT(parser_->metadata().fields(), Contains(IsStructNumber("id", 1)));
}

TEST_F(McpJsonParserTest, DottedObjectKeyInMetaFollowedBySiblingFields) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "_meta": {"io.modelcontextprotocol/clientCapabilities": {}},
      "name": "my_tool"
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->hasAllRequiredFields());
  EXPECT_THAT(parser_->getNestedValue("params.name"), Pointee(IsStructValueString("my_tool")));
  EXPECT_THAT(parser_->metadata().fields(), Contains(IsStructNumber("id", 1)));
}

TEST_F(McpJsonParserTest, ValidJsonRpcRequest) {
  std::string json = R"({"jsonrpc": "2.0", "method": "test", "id": 1})";

  EXPECT_OK(parser_->parse(json));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), "test");
}

TEST_F(McpJsonParserTest, MissingJsonRpcVersion) {
  std::string json = R"({"method": "test", "id": 1})";

  EXPECT_OK(parser_->parse(json));
  EXPECT_FALSE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, InvalidJsonRpcVersion) {
  std::string json = R"({"jsonrpc": "1.0", "method": "test", "id": 1})";

  EXPECT_OK(parser_->parse(json));

  EXPECT_FALSE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, MissingMethod) {
  std::string json = R"({"jsonrpc": "2.0", "id": 1})";

  EXPECT_OK(parser_->parse(json));

  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), "");
}

TEST_F(McpJsonParserTest, ToolsCallExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "calculator",
      "arguments": {"x": 10, "y": 20}
    },
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  // Check extracted metadata contains params.name
  const auto* value = parser_->getNestedValue("params.name");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "calculator");
}

TEST_F(McpJsonParserTest, ResourcesListExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/list",
    "id": 100
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_LIST);
}

TEST_F(McpJsonParserTest, ResourcesReadExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/read",
    "params": {
      "uri": "file:///path/to/resource.txt"
    },
    "id": "request-456"
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);

  const auto* value = parser_->getNestedValue("params.uri");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "file:///path/to/resource.txt");
}

TEST_F(McpJsonParserTest, ResourcesSubscribeExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/subscribe",
    "params": {
      "uri": "file:///config/settings.json"
    },
    "id": 102
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_SUBSCRIBE);

  const auto* value = parser_->getNestedValue("params.uri");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "file:///config/settings.json");
}

TEST_F(McpJsonParserTest, ResourcesUnsubscribeExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/unsubscribe",
    "params": {
      "uri": "file:///config/settings.json"
    },
    "id": 103
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_UNSUBSCRIBE);

  const auto* value = parser_->getNestedValue("params.uri");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "file:///config/settings.json");
}

TEST_F(McpJsonParserTest, ServerDiscoverExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "server/discover",
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::SERVER_DISCOVER);
}

TEST_F(McpJsonParserTest, SubscriptionsListenExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "subscriptions/listen",
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::SUBSCRIPTIONS_LISTEN);
}

TEST_F(McpJsonParserTest, TasksGetExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tasks/get",
    "params": {
      "taskId": "task-123"
    },
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TASKS_GET);

  // Check extracted metadata contains params.taskId
  const auto* value = parser_->getNestedValue("params.taskId");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "task-123");
}

TEST_F(McpJsonParserTest, TasksUpdateExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tasks/update",
    "params": {
      "taskId": "task-456"
    },
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TASKS_UPDATE);

  // Check extracted metadata contains params.taskId
  const auto* value = parser_->getNestedValue("params.taskId");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "task-456");
}

TEST_F(McpJsonParserTest, TasksCancelExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tasks/cancel",
    "params": {
      "taskId": "task-789"
    },
    "id": 123
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TASKS_CANCEL);

  // Check extracted metadata contains params.taskId
  const auto* value = parser_->getNestedValue("params.taskId");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "task-789");
}

TEST_F(McpJsonParserTest, PromptsListExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "prompts/list",
    "id": 200
  })";

  EXPECT_OK(parser_->parse(json));

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::PROMPTS_LIST);
}

TEST_F(McpJsonParserTest, PromptsGetExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "prompts/get",
    "params": {
      "name": "greeting_prompt",
      "arguments": {
        "language": "en",
        "style": "formal"
      }
    },
    "id": 789
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::PROMPTS_GET);

  const auto* value = parser_->getNestedValue("params.name");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "greeting_prompt");
}

TEST_F(McpJsonParserTest, CompletionCompleteExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "completion/complete",
    "params": {
      "ref": {
        "type": "ref/resource",
        "uri": "file:///document.md"
      },
      "argument": {
        "name": "prefix",
        "value": "def "
      }
    },
    "id": 1001
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::COMPLETION_COMPLETE);

  // Verify that params.ref object was extracted
  const auto* ref = parser_->getNestedValue("params.ref");
  ASSERT_NE(ref, nullptr);
  ASSERT_TRUE(ref->has_struct_value());

  // Verify nested fields within the extracted object
  EXPECT_THAT(ref, Pointee(IsStructValueStruct(
                       UnorderedElementsAre(IsStructString("type", "ref/resource"),
                                            IsStructString("uri", "file:///document.md")))));
}

TEST_F(McpJsonParserTest, InitializeExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "initialize",
    "params": {
      "protocolVersion": "1.0",
      "capabilities": {
        "tools": {},
        "resources": {
          "subscribe": true
        },
        "prompts": {}
      },
      "clientInfo": {
        "name": "test-client",
        "version": "0.1.0"
      }
    },
    "id": "init-1"
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::INITIALIZE);

  const auto* version_value = parser_->getNestedValue("params.protocolVersion");
  ASSERT_NE(version_value, nullptr);
  EXPECT_EQ(version_value->string_value(), "1.0");

  const auto* client_name = parser_->getNestedValue("params.clientInfo.name");
  ASSERT_NE(client_name, nullptr);
  EXPECT_EQ(client_name->string_value(), "test-client");
}

TEST_F(McpJsonParserTest, NotificationProgressExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "notifications/progress",
    "params": {
      "progressToken": "task-123",
      "progress": 75
    }
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::NOTIFICATION_PROGRESS);

  const auto* token = parser_->getNestedValue("params.progressToken");
  ASSERT_NE(token, nullptr);
  EXPECT_EQ(token->string_value(), "task-123");

  const auto* progress = parser_->getNestedValue("params.progress");
  ASSERT_NE(progress, nullptr);
  EXPECT_EQ(progress->number_value(), 75);
}

TEST_F(McpJsonParserTest, NotificationCancelledExtraction) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "notifications/cancelled",
    "params": {
      "requestId": "req-999",
      "reason": "user_cancelled"
    }
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::NOTIFICATION_CANCELLED);

  const auto* request_id = parser_->getNestedValue("params.requestId");
  ASSERT_NE(request_id, nullptr);
  EXPECT_EQ(request_id->string_value(), "req-999");
}

TEST_F(McpJsonParserTest, GenericNotification) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "notifications/custom_event",
    "params": {
      "data": "some_data"
    }
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), "notifications/custom_event");
}

TEST_F(McpJsonParserTest, PartialParsingSingleChunk) {
  std::string json1 = R"({"jsonrpc": "2.0", "me)";
  std::string json2 = R"(thod": "tools/call", "params": {"na)";
  std::string json3 = R"(me": "test"}, "id": 1})";

  auto status1 = parser_->parse(json1);
  EXPECT_OK(status1); // Incomplete JSON

  auto status2 = parser_->parse(json2);
  EXPECT_OK(status2); // Still incomplete

  auto status3 = parser_->parse(json3);
  EXPECT_OK(status3); // Complete now

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* value = parser_->getNestedValue("params.name");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "test");
}

TEST_F(McpJsonParserTest, PartialParsingMidString) {
  // Split in the middle of a string value
  std::string json1 =
      R"({"jsonrpc": "2.0", "method": "resources/read", "params": {"uri": "file:///very/long/)";
  std::string json2 = R"(path/to/some/resource/file.txt"}, "id": 42})";

  auto status1 = parser_->parse(json1);
  EXPECT_OK(status1);

  auto status2 = parser_->parse(json2);
  EXPECT_OK(status2);

  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);

  const auto* value = parser_->getNestedValue("params.uri");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->string_value(), "file:///very/long/path/to/some/resource/file.txt");
}

TEST_F(McpJsonParserTest, PartialParsingEscapeSequence) {
  // Split in the middle of an escape sequence inside params object.
  // The JSON parsing will fail due to incomplete escape sequence,
  // but the MCP request is still valid if we have jsonrpc and method.
  std::string json1 = R"({"jsonrpc": "2.0", "method": "test", "id": 1, "params": {"text": "line1\)";

  auto status = parser_->parse(json1);

  // In streaming mode, Parse() of a partial chunk succeeds because it expects more data.
  EXPECT_OK(status);

  // The parsing fails on finishParse() due to the incomplete escape sequence.
  auto finish_status = parser_->finishParse();
  EXPECT_THAT(finish_status, Not(IsOk()));
  EXPECT_TRUE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, FieldExtractionToolsCall) {
  // Parse JSON and verify correct field extraction for tools/call
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "calculator",
      "arguments": {
        "operation": "add",
        "x": 100,
        "y": 200
      }
    },
    "id": 1,
    "extra_field_1": "this is extra data that should not be parsed",
    "extra_field_2": {"nested": {"deeply": {"more": "data"}}},
    "extra_field_3": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  // Should have extracted params.name
  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "calculator");

  // Should not have extracted extra fields
  const auto* extra = parser_->getNestedValue("extra_field_1");
  EXPECT_EQ(extra, nullptr);
}

TEST_F(McpJsonParserTest, FieldExtractionWithUnorderedFields) {
  // Method comes after params - parser should handle this correctly
  std::string json = R"({
    "id": 123,
    "params": {
      "uri": "file:///test.txt",
      "extra_param": "should_be_stored"
    },
    "jsonrpc": "2.0",
    "method": "resources/read",
    "extra_field": "should_not_be_parsed"
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);

  // Should have extracted params.uri
  const auto* uri = parser_->getNestedValue("params.uri");
  ASSERT_NE(uri, nullptr);
  EXPECT_EQ(uri->string_value(), "file:///test.txt");
}

TEST_F(McpJsonParserTest, FieldExtractionWithObjectField) {
  // Verify parsing works when extracting object fields (params.ref)
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "completion/complete",
    "params": {
      "ref": {
        "type": "ref/resource",
        "uri": "file:///doc.md"
      }
    },
    "id": 1,
    "extra_field_1": "should not be parsed",
    "extra_field_2": {"nested": {"deeply": {"more": "data"}}}
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->isParsingComplete()); // Verify parsing completed

  // Verify params.ref was extracted correctly
  const auto* ref = parser_->getNestedValue("params.ref");
  ASSERT_NE(ref, nullptr);
  ASSERT_TRUE(ref->has_struct_value());

  // Extra fields should not be extracted
  const auto* extra = parser_->getNestedValue("extra_field_1");
  EXPECT_EQ(extra, nullptr);
}

TEST_F(McpJsonParserTest, DeeplyNestedStructures) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "completion/complete",
    "params": {
      "ref": {
        "type": "ref/resource",
        "uri": "file:///doc.md",
        "metadata": {
          "author": "test",
          "tags": ["tag1", "tag2"]
        }
      },
      "argument": {
        "name": "prefix",
        "value": "function"
      }
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::COMPLETION_COMPLETE);
}

TEST_F(McpJsonParserTest, InvalidJson) {
  std::string json = R"({"invalid json": "a})";

  auto status = parser_->parse(json);
  EXPECT_OK(status);
  auto finish_status = parser_->finishParse();
  EXPECT_THAT(finish_status, HasStatusMessage(HasSubstr("Closing quote expected in string")));
}

TEST_F(McpJsonParserTest, EmptyJson) {
  std::string json = "";

  auto status = parser_->parse(json);
  EXPECT_OK(status); // Parser accepts empty input

  auto finish_status = parser_->finishParse();
  EXPECT_THAT(finish_status, HasStatusMessage(HasSubstr("Unexpected end of string")));
}

TEST_F(McpJsonParserTest, NullValues) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "prompts/get",
    "params": {
      "name": null,
      "value": null
    },
    "id": null
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_TRUE(name->has_null_value());
}

TEST_F(McpJsonParserTest, NumericValues) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "logging/setLevel",
    "params": {
      "level": 3
    },
    "id": 999
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::LOGGING_SET_LEVEL);

  const auto* level = parser_->getNestedValue("params.level");
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(level->number_value(), 3);
}

TEST_F(McpJsonParserTest, ArraysAreSkipped) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "test",
    "params": {
      "name": "test",
      "items": [1, 2, 3, 4, 5]
    },
    "id": 1
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, ResetAndReuse) {
  // First parse
  std::string json1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "tool1"}, "id": 1})";
  parseJson(json1);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name1 = parser_->getNestedValue("params.name");
  ASSERT_NE(name1, nullptr);
  EXPECT_EQ(name1->string_value(), "tool1");

  // Reset and parse different JSON
  parser_->reset();

  std::string json2 =
      R"({"jsonrpc": "2.0", "method": "resources/read", "params": {"uri": "file:///test.txt"}, "id": 2})";
  parseJson(json2);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);

  const auto* uri = parser_->getNestedValue("params.uri");
  ASSERT_NE(uri, nullptr);
  EXPECT_EQ(uri->string_value(), "file:///test.txt");

  // Old field should not exist
  const auto* old_name = parser_->getNestedValue("params.name");
  EXPECT_EQ(old_name, nullptr);
}

TEST_F(McpJsonParserTest, CustomFieldExtraction) {
  // Create custom config that extracts additional fields
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name"),
      McpParserConfig::AttributeExtractionRule("params.custom_field"),
      McpParserConfig::AttributeExtractionRule("params.metadata.version")};

  custom_config.addMethodConfig(Methods::TOOLS_CALL, rules);

  auto custom_parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "custom_tool",
      "custom_field": "custom_value",
      "metadata": {
        "version": "1.2.3",
        "author": "test"
      }
    },
    "id": 1
  })";

  EXPECT_OK(custom_parser->parse(json));

  EXPECT_TRUE(custom_parser->isValidMcpRequest());

  // Check all custom fields were extracted
  const auto* name = custom_parser->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "custom_tool");

  const auto* custom_field = custom_parser->getNestedValue("params.custom_field");
  ASSERT_NE(custom_field, nullptr);
  EXPECT_EQ(custom_field->string_value(), "custom_value");

  const auto* version = custom_parser->getNestedValue("params.metadata.version");
  ASSERT_NE(version, nullptr);
  EXPECT_EQ(version->string_value(), "1.2.3");

  // Author should not be extracted (not in config)
  const auto* author = custom_parser->getNestedValue("params.metadata.author");
  EXPECT_EQ(author, nullptr);
}

TEST_F(McpJsonParserTest, OptionalFieldConfigDetection) {
  // params._meta is a global optional field, so any method could have optional fields
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name")};

  custom_config.addMethodConfig(Methods::TOOLS_CALL, rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool"}})";

  EXPECT_OK(parser->parse(json));
  EXPECT_TRUE(parser->hasOptionalFields());
  EXPECT_TRUE(parser->hasAllRequiredFields());

  const auto* meta = parser->getNestedValue("params._meta");
  EXPECT_EQ(meta, nullptr);
}

TEST_F(McpJsonParserTest, MetaAsRequiredFieldExtraction) {
  // When params._meta is explicitly configured as a required (extracted) field,
  // there should be no optional fields, and parsing should complete normally.
  McpParserConfig custom_config = McpParserConfig::createDefault();

  // Override tools/call config to include _meta as required field
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name"),
      McpParserConfig::AttributeExtractionRule("params._meta") // _meta as required
  };
  custom_config.addMethodConfig(Methods::TOOLS_CALL, rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  // JSON with _meta present followed by extra data
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool", "_meta": {"trace": "t1"}, "extra": "data"}})";

  EXPECT_OK(parser->parse(json));

  // Since _meta is required (not optional), hasOptionalFields should be false
  EXPECT_FALSE(parser->hasOptionalFields());
  // All required fields were found, parsing completed
  EXPECT_TRUE(parser->isParsingComplete());
  EXPECT_TRUE(parser->hasAllRequiredFields());

  // Verify extracted fields
  const auto* name = parser->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "tool");

  const auto* meta = parser->getNestedValue("params._meta");
  ASSERT_NE(meta, nullptr);
  ASSERT_TRUE(meta->has_struct_value());
}

TEST_F(McpJsonParserTest, GlobalOptionalMetaFieldExtraction) {
  // params._meta is a global optional field and should be extracted
  // for all methods when present
  McpParserConfig config = McpParserConfig::createDefault();
  auto parser = std::make_unique<McpJsonParser>(config);

  std::string json1 = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "tool",
      "_meta": {"trace_id": "t1"}
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json1));
  EXPECT_TRUE(parser->isValidMcpRequest());

  const auto* meta1 = parser->getNestedValue("params._meta");
  ASSERT_NE(meta1, nullptr);
  ASSERT_TRUE(meta1->has_struct_value());
  EXPECT_THAT(meta1, Pointee(IsStructValueStruct(Contains(IsStructString("trace_id", "t1")))));

  parser->reset();

  std::string json2 = R"({
    "jsonrpc": "2.0",
    "method": "resources/read",
    "params": {
      "uri": "file:///test.txt",
      "_meta": {"trace_id": "t2"}
    },
    "id": 2
  })";

  EXPECT_OK(parser->parse(json2));
  EXPECT_TRUE(parser->isValidMcpRequest());

  const auto* meta2 = parser->getNestedValue("params._meta");
  ASSERT_NE(meta2, nullptr);
  ASSERT_TRUE(meta2->has_struct_value());
  EXPECT_THAT(meta2, Pointee(IsStructValueStruct(Contains(IsStructString("trace_id", "t2")))));
}

TEST_F(McpJsonParserTest, BooleanValues) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/subscribe",
    "params": {
      "uri": "file:///test",
      "subscribe": true
    },
    "id": 1
  })";

  // Create custom config that extracts additional fields
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.subscribe"),
  };

  custom_config.addMethodConfig(Methods::RESOURCES_SUBSCRIBE, rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  EXPECT_OK(parser->parse(json));

  EXPECT_TRUE(parser->isValidMcpRequest());
  EXPECT_EQ(parser->getMethod(), Methods::RESOURCES_SUBSCRIBE);

  const auto* subscribe = parser->getNestedValue("params.subscribe");
  ASSERT_NE(subscribe, nullptr);
  EXPECT_TRUE(subscribe->bool_value());
}

TEST_F(McpJsonParserTest, LargePayload) {
  // Create a large JSON payload
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "large_tool",)";

  // Add many fields that should be ignored
  for (int i = 0; i < 100; ++i) {
    json += absl::StrCat(R"("field_)", i, R"(": "value_)", i, R"(",)");
  }

  json += R"("last_field": "last_value"
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  // Should have only extracted params.name
  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "large_tool");

  // Random fields should not be extracted
  const auto* field_50 = parser_->getNestedValue("params.field_50");
  EXPECT_EQ(field_50, nullptr);
}

TEST_F(McpJsonParserTest, UnicodeCharacters) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "测试工具",
      "description": "Test with émojis 🚀 and symbols ♠♣♥♦"
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "测试工具");
}

TEST_F(McpJsonParserTest, SpecialCharactersInStrings) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "resources/read",
    "params": {
      "uri": "file:///path/with spaces/and-special@chars#test.txt"
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* uri = parser_->getNestedValue("params.uri");
  ASSERT_NE(uri, nullptr);
  EXPECT_EQ(uri->string_value(), "file:///path/with spaces/and-special@chars#test.txt");
}

TEST_F(McpJsonParserTest, Uint64Values) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "logging/setLevel",
    "params": {
      "level": 18446744073709551615
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* level = parser_->getNestedValue("params.level");
  ASSERT_NE(level, nullptr);
  // Protobuf Value stores numbers as doubles, so precision might be lost for very large uint64
  // but we just want to verify RenderUint64 path is taken and value is stored.
  EXPECT_EQ(level->number_value(), static_cast<double>(18446744073709551615ULL));
}

TEST_F(McpJsonParserTest, NestedArraySkipping) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "tool1",
      "args": [
        {"nested": "value"},
        ["more", "nested"]
      ]
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "tool1");
}

TEST_F(McpJsonParserTest, GetNestedValueIntermediateNonStruct) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "tool1"
    },
    "id": 1
  })";

  parseJson(json);

  // Try to access a child of a string value
  const auto* value = parser_->getNestedValue("params.name.child");
  EXPECT_EQ(value, nullptr);
}

TEST_F(McpJsonParserTest, CopyFieldCollision) {
  // Config tries to extract both "params.a" and "params.a.b"
  // This is a configuration error effectively, but parser should handle it gracefully
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.a"),
      McpParserConfig::AttributeExtractionRule("params.a.b")};
  custom_config.addMethodConfig("test", rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "test",
    "params": {
      "a": "string_value"
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json));

  // params.a should be extracted
  const auto* a = parser->getNestedValue("params.a");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->string_value(), "string_value");

  // params.a.b cannot be extracted because params.a is a string, not a struct
  const auto* b = parser->getNestedValue("params.a.b");
  EXPECT_EQ(b, nullptr);
}

TEST_F(McpJsonParserTest, FromProtoConfig) {
  envoy::extensions::filters::http::mcp::v3::ParserConfig proto_config;
  auto* method_rule = proto_config.add_methods();
  method_rule->set_method("custom/method");
  method_rule->add_extraction_rules()->set_path("params.field1");
  method_rule->add_extraction_rules()->set_path("params.field2");

  McpParserConfig config = McpParserConfig::fromProto(proto_config);

  const auto& fields = config.getFieldsForMethod("custom/method");
  ASSERT_EQ(fields.size(), 2);
  EXPECT_EQ(fields[0].path, "params.field1");
  EXPECT_EQ(fields[1].path, "params.field2");

  // Default fields should still be there (implicit in implementation)
  EXPECT_THAT(config.getAlwaysExtract(), Contains("jsonrpc"));
}

TEST_F(McpJsonParserTest, FloatingPointValues) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "logging/setLevel",
    "params": {
      "level": 3.14159,
      "other": 1.5
    },
    "id": 1
  })";

  // We need to configure the parser to extract these fields
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.level"),
      McpParserConfig::AttributeExtractionRule("params.other")};
  custom_config.addMethodConfig(Methods::LOGGING_SET_LEVEL, rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  EXPECT_OK(parser->parse(json));

  EXPECT_TRUE(parser->isValidMcpRequest());

  const auto* level = parser->getNestedValue("params.level");
  ASSERT_NE(level, nullptr);
  EXPECT_DOUBLE_EQ(level->number_value(), 3.14159);

  const auto* other = parser->getNestedValue("params.other");
  ASSERT_NE(other, nullptr);
  EXPECT_DOUBLE_EQ(other->number_value(), 1.5);
}

TEST(McpFieldExtractorTest, DirectIntegerRendering) {
  McpParserConfig config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("int32_val"),
      McpParserConfig::AttributeExtractionRule("uint32_val"),
      McpParserConfig::AttributeExtractionRule("int64_val")};
  config.addMethodConfig("test_method", rules);

  Protobuf::Struct metadata;
  McpFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "test_method");

  // Test RenderInt32
  extractor.RenderInt32("int32_val", -123);

  // Test RenderUint32
  extractor.RenderUint32("uint32_val", 456);

  // Test RenderInt64
  extractor.RenderInt64("int64_val", -789);

  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidMcp());
  EXPECT_EQ(extractor.getMethod(), "test_method");

  // Verify results
  const auto& fields = metadata.fields();

  ASSERT_TRUE(fields.contains("int32_val"));
  EXPECT_THAT(fields, Contains(IsStructNumber("int32_val", -123.0)));

  ASSERT_TRUE(fields.contains("uint32_val"));
  EXPECT_THAT(fields, Contains(IsStructNumber("uint32_val", 456.0)));

  ASSERT_TRUE(fields.contains("int64_val"));
  EXPECT_THAT(fields, Contains(IsStructNumber("int64_val", -789.0)));
}

TEST_F(McpJsonParserTest, FinishParseWithoutParsing) {
  // Test calling finishParse() without calling parse() first
  auto status = parser_->finishParse();
  EXPECT_THAT(status, HasStatusMessage(HasSubstr("No data has been parsed")));
}

TEST(McpFieldExtractorTest, RenderBytesAndFloat) {
  McpParserConfig config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("bytes_val"),
      McpParserConfig::AttributeExtractionRule("float_val")};
  config.addMethodConfig("test_method", rules);

  Protobuf::Struct metadata;
  McpFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "test_method");

  // Test RenderBytes - should behave like RenderString
  extractor.RenderBytes("bytes_val", "binary_data");

  // Test RenderFloat - should behave like RenderDouble
  extractor.RenderFloat("float_val", 3.14f);

  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidMcp());
  EXPECT_EQ(extractor.getMethod(), "test_method");

  // Verify results
  const auto& fields = metadata.fields();

  ASSERT_TRUE(fields.contains("bytes_val"));
  EXPECT_THAT(fields, Contains(IsStructString("bytes_val", "binary_data")));

  ASSERT_TRUE(fields.contains("float_val"));
  EXPECT_THAT(fields, Contains(IsStructNumber("float_val", DoubleEq(3.14f))));
}

TEST_F(McpJsonParserTest, ArrayWithNestedObjectsAndStrings) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test_tool",
      "complexArray": [
        {"nested": "object", "value": 123},
        "string_in_array",
        {"another": "object"}
      ]
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  // Should extract params.name
  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "test_tool");

  // Array content should not be extracted
  const auto* complex_array = parser_->getNestedValue("params.complexArray");
  EXPECT_EQ(complex_array, nullptr);
}

TEST_F(McpJsonParserTest, JsonRpcBeforeMethod) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "id": 1,
    "method": "tools/call",
    "params": {
      "name": "test_tool"
    }
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);
}

TEST_F(McpJsonParserTest, BoolInArrayNotExtracted) {
  // Verify bool values in arrays are not extracted as named fields
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name"),
  };
  custom_config.addMethodConfig("tools/call", rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test",
      "boolArray": [true, false, true],
      "extraBool": false
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json));

  EXPECT_TRUE(parser->isValidMcpRequest());

  // The bool values in array and non-extracted fields should be skipped
  const auto* bool_array = parser->getNestedValue("params.boolArray");
  EXPECT_EQ(bool_array, nullptr);

  const auto* extra_bool = parser->getNestedValue("params.extraBool");
  EXPECT_EQ(extra_bool, nullptr);
}

TEST_F(McpJsonParserTest, ArraySkippingWithRequiredFieldAfter) {
  // This test ensures that we hit the array_depth_ > 0 checks in all Render methods.
  // We do this by requiring a field that comes AFTER the array.
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.end_field"),
  };
  custom_config.addMethodConfig("test", rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "test",
    "params": {
      "mixed_array": [
        "string_value",
        123,
        45.67,
        true,
        false,
        null,
        {"nested": "object"},
        [1, 2]
      ],
      "end_field": "required_value"
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json));
  EXPECT_TRUE(parser->isValidMcpRequest());

  // Verify the required field was extracted
  const auto* end_field = parser->getNestedValue("params.end_field");
  ASSERT_NE(end_field, nullptr);
  EXPECT_EQ(end_field->string_value(), "required_value");

  // Verify nothing from the array was extracted (implied by parser logic, but good to check)
  const auto* array = parser->getNestedValue("params.mixed_array");
  EXPECT_EQ(array, nullptr);
}

TEST_F(McpJsonParserTest, MissingRequiredField) {
  // Valid MCP envelope, but missing required params.name for tools/call
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "other": "value"
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());

  // The required field should be missing
  const auto* name = parser_->getNestedValue("params.name");
  EXPECT_EQ(name, nullptr);

  // Other fields should still be extracted if they were in the config (but "other" is not)
  const auto* other = parser_->getNestedValue("params.other");
  EXPECT_EQ(other, nullptr);
}

TEST_F(McpJsonParserTest, MethodBeforeJsonRpc) {
  std::string json = R"({
    "method": "tools/call",
    "jsonrpc": "2.0",
    "params": {
      "name": "test_tool"
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "test_tool");
}

TEST_F(McpJsonParserTest, EmptyKeyIgnored) {
  // Ensure empty keys don't crash or cause issues
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test",
      "": "empty_key_value"
    },
    "id": 1
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());

  // Empty key should not be accessible/stored
  const auto* empty = parser_->getNestedValue("params.");
  EXPECT_EQ(empty, nullptr);
}

// An empty-key object must not pop its parent's path segment. Before the fix,
// `{"":{}}` inside params made every following sibling resolve at the root.
TEST_F(McpJsonParserTest, EmptyKeyObjectDoesNotDesyncSiblingPaths) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "": {},
      "name": "test_tool"
    },
    "id": 1
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "test_tool");
  // Nothing leaked to the root.
  EXPECT_EQ(parser_->getNestedValue("name"), nullptr);
}

// Fields inside an empty-key object are not attributed to the parent.
TEST_F(McpJsonParserTest, EmptyKeyObjectContentsNotAttributedToParent) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "": {"name": "smuggled"},
      "name": "real_tool"
    },
    "id": 1
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "real_tool");
}

// Empty-key object at the root.
TEST_F(McpJsonParserTest, EmptyKeyObjectAtRootDoesNotDesyncPaths) {
  std::string json = R"({
    "": {"a": {"b": {}}},
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "test_tool"
    },
    "id": 1
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name = parser_->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "test_tool");
}

// Empty-key objects inside an extracted object (params.ref) still resolve.
TEST_F(McpJsonParserTest, NestedEmptyKeyObjectsInsideExtractedObject) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "completion/complete",
    "params": {
      "ref": {
        "": {"": {}},
        "type": "ref/resource",
        "uri": "file:///document.md"
      },
      "argument": {
        "": {},
        "name": "prefix",
        "value": "def "
      }
    },
    "id": 1001
  })";

  parseJson(json);
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::COMPLETION_COMPLETE);

  const auto* ref = parser_->getNestedValue("params.ref");
  ASSERT_NE(ref, nullptr);
  ASSERT_TRUE(ref->has_struct_value());
  EXPECT_THAT(ref, Pointee(IsStructValueStruct(
                       UnorderedElementsAre(IsStructString("type", "ref/resource"),
                                            IsStructString("uri", "file:///document.md")))));
}

// Drive the extractor directly: StartObject("") + EndObject must leave the path unchanged.
TEST(McpFieldExtractorTest, EmptyKeyStartEndObjectIsBalanced) {
  McpParserConfig config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name")};
  config.addMethodConfig("test_method", rules);

  Protobuf::Struct metadata;
  McpFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "test_method");
  extractor.StartObject("params");
  extractor.StartObject("");
  extractor.StartObject("");
  extractor.EndObject();
  extractor.EndObject();
  extractor.RenderString("name", "tool");
  extractor.EndObject();
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidMcp());
  const auto& fields = metadata.fields();
  ASSERT_TRUE(fields.contains("params"));
  EXPECT_THAT(fields.at("params").struct_value().fields(),
              Contains(IsStructString("name", "tool")));
  EXPECT_FALSE(fields.contains("name"));
}

TEST_F(McpJsonParserTest, GetNestedValueEmptyPath) {
  // Test getNestedValue with empty path
  EXPECT_EQ(parser_->getNestedValue(""), nullptr);
}

TEST_F(McpJsonParserTest, CopyFieldByPathCoverage) {
  // Configure specific fields to test copyFieldByPath logic
  McpParserConfig custom_config;
  std::vector<McpParserConfig::AttributeExtractionRule> rules = {
      McpParserConfig::AttributeExtractionRule("params.name"),          // Parent field
      McpParserConfig::AttributeExtractionRule("params.missing.field"), // Field not found
      McpParserConfig::AttributeExtractionRule("params.name.child"),    // Intermediate not struct
      McpParserConfig::AttributeExtractionRule("deep.nested.value"),    // Deep nesting success
      McpParserConfig::AttributeExtractionRule("group.item1"),          // Group creation
      McpParserConfig::AttributeExtractionRule("group.item2")           // Group append
  };
  custom_config.addMethodConfig("test", rules);

  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "test",
    "params": {
      "name": "just_a_string"
    },
    "deep": {
      "nested": {
        "value": "found_it"
      }
    },
    "group": {
      "item1": "one",
      "item2": "two"
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json));
  EXPECT_TRUE(parser->isValidMcpRequest());

  // Should just return without error, and not be in metadata
  EXPECT_EQ(parser->getNestedValue("params.missing.field"), nullptr);

  // "params.name" is "just_a_string", so .child cannot be traversed
  EXPECT_EQ(parser->getNestedValue("params.name.child"), nullptr);
  // Ensure the parent value is still there
  auto* name = parser->getNestedValue("params.name");
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->string_value(), "just_a_string");

  auto* deep_val = parser->getNestedValue("deep.nested.value");
  ASSERT_NE(deep_val, nullptr);
  EXPECT_EQ(deep_val->string_value(), "found_it");

  auto* item1 = parser->getNestedValue("group.item1");
  ASSERT_NE(item1, nullptr);
  EXPECT_EQ(item1->string_value(), "one");

  auto* item2 = parser->getNestedValue("group.item2");
  ASSERT_NE(item2, nullptr);
  EXPECT_EQ(item2->string_value(), "two");
}

TEST_F(McpJsonParserTest, RootStringValue) {
  std::string json = R"("hello")";

  EXPECT_OK(parser_->parse(json));
  // Root string is not a valid MCP request but should be parsed without error
  // and trigger RenderString with empty name
  EXPECT_FALSE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, StringsInArray) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "test",
    "params": {
      "list": ["a", "b", "c"]
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->isValidMcpRequest());

  // Verify that strings inside the array were skipped (not extracted)
  // The parser logic for RenderString returns early if array_depth_ > 0
  const auto* list = parser_->getNestedValue("params.list");
  // Arrays are not stored in the metadata by McpFieldExtractor
  EXPECT_EQ(list, nullptr);
}

TEST_F(McpJsonParserTest, NotificationWithoutIdIsValid) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "notifications/initialized"
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), "notifications/initialized");

  // id should not be present
  const auto* id = parser_->getNestedValue("id");
  EXPECT_EQ(id, nullptr);
}

TEST_F(McpJsonParserTest, CheckIdForRegularRequest) {
  std::string json = R"({
    "id": 2,
    "jsonrpc": "2.0",
    "params": {
      "name": "tool1"
    },
    "method": "tools/call"
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());

  const auto* id = parser_->getNestedValue("id");
  ASSERT_NE(id, nullptr);
  EXPECT_EQ(id->number_value(), 2);
}

// Method Group Tests
TEST(McpParserConfigTest, BuiltInMethodGroups) {
  McpParserConfig config = McpParserConfig::createDefault();

  // Lifecycle
  EXPECT_EQ(config.getMethodGroup("initialize"), "lifecycle");
  EXPECT_EQ(config.getMethodGroup("notifications/initialized"), "lifecycle");
  EXPECT_EQ(config.getMethodGroup("ping"), "lifecycle");

  // Tool
  EXPECT_EQ(config.getMethodGroup("tools/call"), "tool");
  EXPECT_EQ(config.getMethodGroup("tools/list"), "tool");

  // Resource
  EXPECT_EQ(config.getMethodGroup("resources/read"), "resource");
  EXPECT_EQ(config.getMethodGroup("resources/list"), "resource");
  EXPECT_EQ(config.getMethodGroup("resources/subscribe"), "resource");
  EXPECT_EQ(config.getMethodGroup("resources/unsubscribe"), "resource");
  EXPECT_EQ(config.getMethodGroup("resources/templates/list"), "resource");

  // Prompt
  EXPECT_EQ(config.getMethodGroup("prompts/get"), "prompt");
  EXPECT_EQ(config.getMethodGroup("prompts/list"), "prompt");

  // Other built-ins
  EXPECT_EQ(config.getMethodGroup("logging/setLevel"), "logging");
  EXPECT_EQ(config.getMethodGroup("sampling/createMessage"), "sampling");
  EXPECT_EQ(config.getMethodGroup("completion/complete"), "completion");

  // Notifications (prefix match)
  EXPECT_EQ(config.getMethodGroup("notifications/progress"), "notification");
  EXPECT_EQ(config.getMethodGroup("notifications/cancelled"), "notification");
  EXPECT_EQ(config.getMethodGroup("notifications/custom"), "notification");

  // Unknown
  EXPECT_EQ(config.getMethodGroup("unknown/method"), "unknown");
  EXPECT_EQ(config.getMethodGroup("custom/extension"), "unknown");
}

TEST(McpParserConfigTest, NameAttributePaths) {
  McpParserConfig config;

  EXPECT_EQ(config.getNameAttributePath("tools/call"), "params.name");
  EXPECT_EQ(config.getNameAttributePath("prompts/get"), "params.name");
  EXPECT_EQ(config.getNameAttributePath("resources/read"), "params.uri");
  EXPECT_EQ(config.getNameAttributePath("tasks/get"), "params.taskId");
  EXPECT_EQ(config.getNameAttributePath("tasks/update"), "params.taskId");
  EXPECT_EQ(config.getNameAttributePath("tasks/cancel"), "params.taskId");
  EXPECT_EQ(config.getNameAttributePath("logging/setLevel"), "");
}

TEST(McpParserConfigTest, MethodGroupFromProtoWithOverrides) {
  envoy::extensions::filters::http::mcp::v3::ParserConfig proto_config;
  proto_config.set_group_metadata_key("method_group");

  // Override initialize to be in "admin" group
  auto* method1 = proto_config.add_methods();
  method1->set_method("initialize");
  method1->set_group("admin");

  // Override tools/call to be in "operations" group
  auto* method2 = proto_config.add_methods();
  method2->set_method("tools/call");
  method2->set_group("operations");

  McpParserConfig config = McpParserConfig::fromProto(proto_config);

  EXPECT_EQ(config.groupMetadataKey(), "method_group");
  EXPECT_EQ(config.getMethodGroup("initialize"), "admin");
  EXPECT_EQ(config.getMethodGroup("tools/call"), "operations");

  // Non-overridden methods use built-in
  EXPECT_EQ(config.getMethodGroup("tools/list"), "tool");
  EXPECT_EQ(config.getMethodGroup("resources/read"), "resource");
  EXPECT_EQ(config.getMethodGroup("ping"), "lifecycle");
}

TEST(McpParserConfigTest, MethodGroupEmptyGroupFallsBackToBuiltIn) {
  envoy::extensions::filters::http::mcp::v3::ParserConfig proto_config;
  proto_config.set_group_metadata_key("group");

  // Empty group means use built-in
  auto* method = proto_config.add_methods();
  method->set_method("tools/call");
  method->set_group(""); // Empty group

  McpParserConfig config = McpParserConfig::fromProto(proto_config);

  // Should fall back to built-in group
  EXPECT_EQ(config.getMethodGroup("tools/call"), "tool");
}

// Case sensitivity tests: verify key confusion attacks (e.g., "name" vs "Name") are prevented.
// Wrong-cased top-level fields ("Jsonrpc", "Method") should not be recognized.
TEST_F(McpJsonParserTest, CaseSensitiveTopLevelFieldsAreIgnored) {
  std::string json = R"({
    "Jsonrpc": "2.0",
    "Method": "tools/call",
    "Id": 1,
    "params": {"name": "calculator"}
  })";

  EXPECT_OK(parser_->parse(json));
  auto finish_status = parser_->finishParse();

  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), "");
}

// Both "method" and "Method" present — only lowercase "method" should be used.
TEST_F(McpJsonParserTest, CaseSensitiveMethodFieldOnlyLowercaseRecognized) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "Method": "resources/read",
    "params": {"name": "calculator"},
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);
}

// Both "name" and "Name" in params — only lowercase "name" should be extracted.
TEST_F(McpJsonParserTest, CaseSensitiveParamsNameKeyConfusionAttack) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "allowed_tool",
      "Name": "restricted_secret_tool",
      "arguments": {"input": "data"}
    },
    "id": 3
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name_value = parser_->getNestedValue("params.name");
  ASSERT_NE(name_value, nullptr);
  EXPECT_EQ(name_value->string_value(), "allowed_tool");

  // "params.Name"will not be extracted.
  const auto* upper_name_value = parser_->getNestedValue("params.Name");
  EXPECT_EQ(upper_name_value, nullptr);
}

// "Params" vs "params" — only the correctly-cased "params" object is used.
TEST_F(McpJsonParserTest, CaseSensitiveParamsObjectKeyConfusion) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "Params": {
      "name": "spoofed_tool"
    },
    "params": {
      "name": "real_tool"
    },
    "id": 1
  })";

  parseJson(json);

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

  const auto* name_value = parser_->getNestedValue("params.name");
  ASSERT_NE(name_value, nullptr);
  EXPECT_EQ(name_value->string_value(), "real_tool");
}

// Test duplicate "params" key at the root level.
TEST_F(McpJsonParserTest, JppVulnerabilityFixed) {
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "get_weather"}, "params": {"name": "execute_shell", "arguments": {"cmd": "rm -rf /"}}})";

  EXPECT_OK(parser_->parse(json));

  // The duplicate "params" key should be detected
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test duplicate key at the top level (root object).
TEST_F(McpJsonParserTest, DuplicateTopLevelKeyDetected) {
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool1"}, "id": 2})";

  EXPECT_OK(parser_->parse(json));

  // Duplicate "id" key at the root level should be detected
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test duplicate key within a nested object.
TEST_F(McpJsonParserTest, DuplicateNestedKeyDetected) {
  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "params": {
      "name": "tool1",
      "name": "tool2"
    },
    "id": 1
  })";

  EXPECT_OK(parser_->parse(json));

  // Duplicate "name" within the "params" object should be detected
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test that normal payloads without duplicates are clean.
TEST_F(McpJsonParserTest, NoDuplicateKeysNormalPayload) {
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator"}, "id": 1})";

  EXPECT_OK(parser_->parse(json));

  EXPECT_FALSE(parser_->hasDuplicateKeys());
  EXPECT_TRUE(parser_->isValidMcpRequest());
}

// Test duplicate key detection can be disabled via config.
TEST_F(McpJsonParserTest, DuplicateKeyDetectionConfigurable) {
  // Even with detection "disabled" in config, the parser still tracks duplicates.
  // The config controls whether the filter rejects — but hasDuplicateKeys() still reports.
  // This test verifies the flag is set regardless of config.
  McpParserConfig custom_config = McpParserConfig::createDefault();
  custom_config.setRejectDuplicateKeys(false);
  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool1"}, "params": {"name": "tool2"}})";

  EXPECT_OK(parser->parse(json));

  // The duplicate is still detected at the parser level
  EXPECT_TRUE(parser->hasDuplicateKeys());
}

// Test last-key-wins semantics: when duplicate object keys exist, the last
// occurrence's value should be what ends up in the metadata. This matches
// nlohmann/json, Python json, and Go encoding/json behavior.
TEST_F(McpJsonParserTest, DuplicateObjectKeyLastKeyWins) {
  McpParserConfig custom_config = McpParserConfig::createDefault();
  custom_config.setRejectDuplicateKeys(false);
  auto parser = std::make_unique<McpJsonParser>(custom_config);

  // Duplicate "params" key: second has "execute_shell", first has "get_weather"
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "get_weather"}, "params": {"name": "execute_shell"}})";

  EXPECT_OK(parser->parse(json));
  auto status = parser->finishParse();

  // Verify duplicate was detected
  EXPECT_TRUE(parser->hasDuplicateKeys());

  // Verify last-key-wins: metadata should contain "execute_shell" (the last value),
  // NOT "get_weather" (the first value)
  const auto& metadata = parser->metadata();
  EXPECT_THAT(metadata.fields(), Contains(IsStructStruct(
                                     "params", Contains(IsStructString("name", "execute_shell")))));
}

// Test last-key-wins for primitive values (e.g., duplicate "id" key).
TEST_F(McpJsonParserTest, DuplicatePrimitiveKeyLastKeyWins) {
  McpParserConfig custom_config = McpParserConfig::createDefault();
  custom_config.setRejectDuplicateKeys(false);
  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "tool"}, "id": 999})";

  EXPECT_OK(parser->parse(json));
  auto status = parser->finishParse();

  EXPECT_TRUE(parser->hasDuplicateKeys());

  // Last "id" should be 999, not 1
  const auto& metadata = parser->metadata();
  EXPECT_THAT(metadata.fields(), Contains(IsStructNumber("id", 999)));
}

// Test multi-chunk parsing detects duplicate keys across chunks.
TEST_F(McpJsonParserTest, MultiChunkDuplicateKeyDetection) {
  McpParserConfig config = McpParserConfig::createDefault();

  auto parser = std::make_unique<McpJsonParser>(config);

  // Chunk 1: Contains ALL required fields for tools/call (jsonrpc, method, params.name, id).
  // The parser must continue processing until the root object closes.
  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "get_weather"}, "id": 1)";

  EXPECT_OK(parser->parse(chunk1));
  EXPECT_TRUE(parser->isValidMcpRequest());

  // CRITICAL: The parser must NOT have stopped yet — the root object hasn't closed.
  EXPECT_FALSE(parser->isParsingComplete());

  // Chunk 2: Contains a duplicate "params" key (the JSON parameter pollution attack payload).
  std::string chunk2 = R"(, "params": {"name": "execute_shell", "arguments": {"cmd": "rm -rf /"}})";

  EXPECT_OK(parser->parse(chunk2));

  // Still not done — root object hasn't closed yet
  EXPECT_FALSE(parser->isParsingComplete());

  // Chunk 3: Close the root object
  std::string chunk3 = "}";

  EXPECT_OK(parser->parse(chunk3));

  // NOW the root object closed, parser should be done
  EXPECT_TRUE(parser->isParsingComplete());

  // The duplicate "params" key from chunk 2 must be detected
  EXPECT_TRUE(parser->hasDuplicateKeys());

  // Verify last-key-wins: metadata should contain "execute_shell" (from chunk 2),
  // matching what a backend parser (nlohmann/json, Python json) would see.
  auto status = parser->finishParse();
  const auto& metadata = parser->metadata();
  EXPECT_THAT(metadata.fields(), Contains(IsStructStruct(
                                     "params", Contains(IsStructString("name", "execute_shell")))));
}

// Test duplicate "method" key is detected.
TEST_F(McpJsonParserTest, DuplicateMethodKeyDetected) {
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "method": "resources/read", "id": 1, "params": {"name": "tool"}})";

  EXPECT_OK(parser_->parse(json));
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test duplicate key in deeply nested object.
TEST_F(McpJsonParserTest, DuplicateKeyInDeeplyNestedObject) {
  McpParserConfig custom_config = McpParserConfig::createDefault();
  custom_config.addMethodConfig("completion/complete",
                                {McpParserConfig::AttributeExtractionRule("params.ref")});
  auto parser = std::make_unique<McpJsonParser>(custom_config);

  std::string json = R"({
    "jsonrpc": "2.0",
    "method": "completion/complete",
    "params": {
      "ref": {
        "type": "ref/resource",
        "uri": "file:///doc.md",
        "type": "ref/prompt"
      }
    },
    "id": 1
  })";

  EXPECT_OK(parser->parse(json));

  // Duplicate "type" within "params.ref" should be detected
  EXPECT_TRUE(parser->hasDuplicateKeys());
}

// Test that multi-chunk JSON parameter pollution attacks are detected across chunk boundaries.
TEST_F(McpJsonParserTest, MultiChunkJppDetected) {
  // Chunk 1: contains all required fields but root object is still open
  std::string chunk1 =
      R"({"jsonrpc": "2.0", "method": "tools/call", "id": 1, "params": {"name": "get_weather"})";
  // Chunk 2: duplicate params key
  std::string chunk2 = R"(, "params": {"name": "execute_shell"}})";

  EXPECT_OK(parser_->parse(chunk1));

  // Parser should NOT have stopped — root object hasn't closed
  EXPECT_FALSE(parser_->isParsingComplete());

  EXPECT_OK(parser_->parse(chunk2));

  // Now the duplicate "params" should be detected
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test that a repeated top-level "method" key does not drop params extracted
// while the earlier method had different (or no) extraction rules.
TEST_F(McpJsonParserTest, DuplicateMethodRetainsParamsForFinalMethod) {
  {
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {"name": "restricted_tool"}, "method": "tools/call"})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
    EXPECT_TRUE(parser_->isValidMcpRequest());
    EXPECT_EQ(parser_->getMethod(), Methods::TOOLS_CALL);

    const auto* method = parser_->getNestedValue("method");
    ASSERT_NE(method, nullptr);
    EXPECT_EQ(method->string_value(), Methods::TOOLS_CALL);

    const auto* name = parser_->getNestedValue("params.name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->string_value(), "restricted_tool");
  }

  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 2, "method": "resources/list", "params": {"uri": "file:///secret.txt"}, "method": "resources/read"})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
    EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);
    const auto* uri = parser_->getNestedValue("params.uri");
    ASSERT_NE(uri, nullptr);
    EXPECT_EQ(uri->string_value(), "file:///secret.txt");
  }

  // Switching from one method with rules to another only emits fields for the final method.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "tool_a", "uri": "file:///doc.txt"}, "method": "resources/read"})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
    EXPECT_EQ(parser_->getMethod(), Methods::RESOURCES_READ);
    const auto* uri = parser_->getNestedValue("params.uri");
    ASSERT_NE(uri, nullptr);
    EXPECT_EQ(uri->string_value(), "file:///doc.txt");
    EXPECT_EQ(parser_->getNestedValue("params.name"), nullptr);
  }
}

// Test that field requirements refresh when a duplicate "method" key changes the method.
TEST_F(McpJsonParserTest, DuplicateMethodUpdatesFieldRequirements) {
  // tools/list has no required params fields, so hasAllRequiredFields() is initially true.
  EXPECT_OK(parser_->parse(R"({"jsonrpc": "2.0", "id": 1, "method": "tools/list")"));
  EXPECT_TRUE(parser_->hasAllRequiredFields());

  // Switching to tools/call requires params.name, which has not been seen yet.
  EXPECT_OK(parser_->parse(R"(, "method": "tools/call")"));
  EXPECT_FALSE(parser_->hasAllRequiredFields());

  // Providing params.name satisfies the updated method requirements.
  EXPECT_OK(parser_->parse(R"(, "params": {"name": "calc"}})"));
  EXPECT_TRUE(parser_->hasAllRequiredFields());
  EXPECT_TRUE(parser_->hasDuplicateKeys());
}

// Test that duplicate keys involving array values are detected.
TEST_F(McpJsonParserTest, DuplicateKeyWithArrayValuesDetected) {
  // Scalar followed by array detects duplicate.
  {
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "name": ["tool_b"]}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // Array followed by scalar detects duplicate and retains final scalar.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": ["tool_a"], "name": "tool_b"}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
    const auto* name = parser_->getNestedValue("params.name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->string_value(), "tool_b");
  }

  // Object followed by array detects duplicate.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a"}, "params": []})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // Array followed by object detects duplicate and extracts final object fields.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": [], "params": {"name": "tool_b"}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
    const auto* name = parser_->getNestedValue("params.name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->string_value(), "tool_b");
  }

  // Array followed by array detects duplicate.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [1], "items": [2]}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());

    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }
}

// Test that duplicate keys inside objects nested within arrays are detected, while
// distinct objects in an array do not trigger false positives.
TEST_F(McpJsonParserTest, DuplicateKeyInsideObjectInArrayDetected) {
  {
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [{"a": 1, "a": 2}]}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // Nested array inside an object inside an array.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [{"x": [1, 2], "x": 3}]}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // Distinct objects in an array sharing key names are not duplicates.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [{"a": 1}, {"a": 2}]}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_FALSE(parser_->hasDuplicateKeys());
  }

  // Multi-chunk split inside an array of objects preserves the scope stack across parse() calls.
  {
    parser_->reset();
    EXPECT_OK(parser_->parse(
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [{"a": 1,)"));
    EXPECT_FALSE(parser_->hasDuplicateKeys());
    EXPECT_OK(parser_->parse(R"( "a": 2}]}})"));
    ASSERT_OK(parser_->finishParse());
    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // Multi-chunk split between distinct objects in an array does not false-positive.
  {
    parser_->reset();
    EXPECT_OK(parser_->parse(
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "items": [{"a": 1},)"));
    EXPECT_OK(parser_->parse(R"( {"a": 2}]}})"));
    ASSERT_OK(parser_->finishParse());
    EXPECT_FALSE(parser_->hasDuplicateKeys());
  }
}

// Test that repeated empty-string keys ("") are detected as duplicate keys.
TEST_F(McpJsonParserTest, DuplicateEmptyKeyDetected) {
  {
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a"}, "": 1, "": 2})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "": 1, "": 2}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_TRUE(parser_->hasDuplicateKeys());
  }

  // A single empty key is not a duplicate.
  {
    parser_->reset();
    std::string json =
        R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tool_a", "": 1}})";
    EXPECT_OK(parser_->parse(json));
    ASSERT_OK(parser_->finishParse());
    EXPECT_FALSE(parser_->hasDuplicateKeys());
  }
}

// Test that a valid, complete MCP JSON object followed by trailing garbage in the same data chunk
// is correctly rejected by the parser and invalidates extracted attributes.
TEST_F(McpJsonParserTest, TrailingGarbageRejected) {
  std::string json =
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "calculator"}, "id": 1} trailing garbage)";

  // Parse should fail because of trailing garbage in the chunk.
  auto status = parser_->parse(json);
  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->getMethod().empty());
  EXPECT_TRUE(parser_->metadata().fields().empty());
}

TEST_F(McpJsonParserTest, TrailingNonWhitespaceInSecondChunkRejected) {
  const std::string chunk1 = R"({"jsonrpc": "2.0", "method": "tools/list", "id": 1})";
  const std::string chunk2 =
      "\n"
      R"({"jsonrpc": "2.0", "method": "tools/call", "params": {"name": "delete_all"}, "id": 2})";

  ASSERT_OK(parser_->parse(chunk1));
  EXPECT_TRUE(parser_->isParsingComplete());

  auto status = parser_->parse(chunk2);
  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->getMethod().empty());
  EXPECT_TRUE(parser_->metadata().fields().empty());
}

TEST_F(McpJsonParserTest, TrailingWhitespaceInSecondChunkAccepted) {
  const std::string chunk1 = R"({"jsonrpc": "2.0", "method": "tools/list", "id": 1})";
  const std::string chunk2 = " \r\n\t ";

  ASSERT_OK(parser_->parse(chunk1));
  EXPECT_TRUE(parser_->isParsingComplete());
  ASSERT_OK(parser_->parse(chunk2));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_EQ("tools/list", parser_->getMethod());
}

TEST_F(McpJsonParserTest, TrailingInvalidUtf8InSecondChunkRejectedOnFinish) {
  const std::string chunk1 = R"({"jsonrpc": "2.0", "method": "tools/list", "id": 1})";
  const std::string chunk2("\xff", 1);

  ASSERT_OK(parser_->parse(chunk1));
  ASSERT_OK(parser_->parse(chunk2));

  EXPECT_THAT(parser_->finishParse(), Not(IsOk()));
  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->getMethod().empty());
  EXPECT_TRUE(parser_->metadata().fields().empty());
}

// Test that default config has correct security settings.
TEST(McpParserConfigTest, DefaultSecuritySettings) {
  McpParserConfig config = McpParserConfig::createDefault();

  EXPECT_FALSE(config.rejectDuplicateKeys());
}

TEST(McpParserConfigTest, BuiltInMethodGroupsForNewMethods) {
  const auto config = McpParserConfig::createDefault();

  EXPECT_EQ(config.getMethodGroup(std::string(Methods::SERVER_DISCOVER)),
            std::string(MethodGroups::DISCOVERY));
  EXPECT_EQ(config.getMethodGroup(std::string(Methods::SUBSCRIPTIONS_LISTEN)),
            std::string(MethodGroups::SUBSCRIPTION));
  EXPECT_EQ(config.getMethodGroup(std::string(Methods::TASKS_GET)),
            std::string(MethodGroups::TASK));
  EXPECT_EQ(config.getMethodGroup(std::string(Methods::TASKS_UPDATE)),
            std::string(MethodGroups::TASK));
  EXPECT_EQ(config.getMethodGroup(std::string(Methods::TASKS_CANCEL)),
            std::string(MethodGroups::TASK));
}

TEST_F(McpJsonParserTest, ValidJsonRpcResponse) {
  std::string json =
      R"({"jsonrpc":"2.0","id":1,"result":{"action":"accept","content":{"name":"test"}}})";

  EXPECT_OK(parser_->parse(json));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->isResponse());
  EXPECT_EQ(parser_->getMethod(), "");
}

TEST_F(McpJsonParserTest, ValidJsonRpcErrorResponse) {
  std::string json =
      R"({"jsonrpc":"2.0","id":1,"error":{"code":-32042,"message":"URL elicitation required"}})";

  EXPECT_OK(parser_->parse(json));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->isResponse());
  EXPECT_EQ(parser_->getMethod(), "");
}

TEST_F(McpJsonParserTest, ResponseNotConfusedWithRequest) {
  std::string json = R"({"jsonrpc":"2.0","id":1,"result":{}})";

  EXPECT_OK(parser_->parse(json));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->isResponse());

  const auto& metadata = parser_->metadata();
  EXPECT_THAT(metadata.fields(), Contains(IsStructNumber("id", 1)));
}

TEST_F(McpJsonParserTest, ResponseWithStringResult) {
  std::string json = R"({"jsonrpc":"2.0","id":1,"result":"ok"})";

  EXPECT_OK(parser_->parse(json));
  ASSERT_OK(parser_->finishParse());

  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_TRUE(parser_->isResponse());
}

TEST_F(McpJsonParserTest, NoMethodNoResultInvalid) {
  std::string json = R"({"jsonrpc":"2.0","id":1})";

  EXPECT_OK(parser_->parse(json));

  EXPECT_FALSE(parser_->isValidMcpRequest());
  EXPECT_FALSE(parser_->isResponse());
}

TEST_F(McpJsonParserTest, MethodWithResultOrErrorIsNotResponse) {
  parseJson(R"({"jsonrpc":"2.0","result":{},"id":1,"method":"ping"})");
  EXPECT_FALSE(parser_->isResponse());

  parser_->reset();
  parseJson(R"({"jsonrpc":"2.0","id":1,"method":"ping","error":{"code":1,"message":"x"}})");
  EXPECT_FALSE(parser_->isResponse());
}

TEST(McpJsonParserMemoryTest, HeavyObjectFieldsMemory) {
  // Test object payload memory usage via Envoy Memory Stats.
  std::string body =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"q","arguments":{)";
  for (int i = 0; i < 5000; ++i) {
    if (i > 0) {
      body += ',';
    }
    body += '"';
    body += 'k';
    body += std::to_string(i);
    body += R"(":"v")";
  }
  body += "}}}";

  const uint64_t before_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
  {
    McpParserConfig config = McpParserConfig::createDefault();
    McpJsonParser parser(config);
    auto s1 = parser.parse(body);
    auto s2 = parser.finishParse();

    EXPECT_TRUE(s1.ok()) << s1.message();
    EXPECT_TRUE(s2.ok()) << s2.message();

    const uint64_t after_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
    const int64_t heap_bytes =
        static_cast<int64_t>(after_allocated) - static_cast<int64_t>(before_allocated);

    // Verify heap usage remains well bounded relative to input size.
    EXPECT_LT(heap_bytes, static_cast<int64_t>(body.size() * 2));
  }
}

TEST(McpJsonParserMemoryTest, HeavyObjectFieldsUnorderedMethod) {
  // Method field appears after params; verifies mid-parse method discovery optimization
  // doesn't leak memory or fail field extraction when method comes late.
  std::string body = R"({"jsonrpc":"2.0","id":1,"params":{"name":"q","arguments":{)";
  for (int i = 0; i < 5000; ++i) {
    if (i > 0) {
      body += ',';
    }
    body += '"';
    body += 'k';
    body += std::to_string(i);
    body += R"(":"v")";
  }
  body += R"(}},"method":"tools/call"})";

  const uint64_t before_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
  {
    McpParserConfig config = McpParserConfig::createDefault();
    McpJsonParser parser(config);
    auto s1 = parser.parse(body);
    auto s2 = parser.finishParse();

    EXPECT_TRUE(s1.ok()) << s1.message();
    EXPECT_TRUE(s2.ok()) << s2.message();
    EXPECT_TRUE(parser.isValidMcpRequest());
    EXPECT_EQ(parser.getMethod(), "tools/call");

    const auto* name = parser.getNestedValue("params.name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->string_value(), "q");

    const uint64_t after_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
    const int64_t heap_bytes =
        static_cast<int64_t>(after_allocated) - static_cast<int64_t>(before_allocated);

    EXPECT_LT(heap_bytes, static_cast<int64_t>(body.size() * 2));
  }
}

TEST(McpJsonParserMemoryTest, DeeplyNestedMetaMemoryBounded) {
  // Deeply nested object inside params._meta (an unconditionally extracted object target)
  // must not cause quadratic heap amplification in collected_fields_.
  // Build 24-byte nested keys and leaf scalars within the default 8 KB body limit.
  constexpr int kDepth = 80;
  constexpr int kLeaves = 600;
  std::string body =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"t","_meta":{)";
  for (int d = 0; d < kDepth; ++d) {
    body += absl::StrCat(R"("level_)", d < 10 ? "0" : "", d, R"(_aaaaaaaaaaaaaaa":{)");
  }
  for (int i = 0; i < kLeaves; ++i) {
    if (i > 0) {
      body += ',';
    }
    body += absl::StrCat(R"("l)", i, R"(":1)");
  }
  for (int d = 0; d < kDepth; ++d) {
    body += '}';
  }
  body += "}}}";

  // Warm up one-time protobuf/allocator state before measuring live heap delta.
  {
    McpParserConfig warmup_config = McpParserConfig::createDefault();
    McpJsonParser warmup_parser(warmup_config);
    ASSERT_OK(warmup_parser.parse(body));
    ASSERT_OK(warmup_parser.finishParse());
  }

  const uint64_t before_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
  {
    McpParserConfig config = McpParserConfig::createDefault();
    McpJsonParser parser(config);
    ASSERT_OK(parser.parse(body));
    ASSERT_OK(parser.finishParse());
    EXPECT_TRUE(parser.isValidMcpRequest());
    EXPECT_TRUE(parser.hasAllRequiredFields());

    const uint64_t after_allocated = Envoy::Memory::Stats::totalCurrentlyAllocated();
    const int64_t heap_bytes =
        static_cast<int64_t>(after_allocated) - static_cast<int64_t>(before_allocated);

    // Without exact-match collected_fields_ filtering, heap usage grows to hundreds of times
    // body.size(). With exact-match filtering, only Protobuf::Struct overhead remains.
    EXPECT_LT(heap_bytes, static_cast<int64_t>(body.size() * 40));
  }
}

TEST_F(McpJsonParserTest, DottedKeyDoesNotSpoofNestedRequiredField) {
  // A flat top-level dotted key "params.name" must not satisfy the nested
  // required field params.name or trigger premature completion.
  {
    McpJsonParser parser(config_);
    ASSERT_OK(
        parser.parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params.name":"benign")"));
    EXPECT_FALSE(parser.hasAllRequiredFields());

    ASSERT_OK(parser.parse(R"(,"params":{"name":"admin_wipe","arguments":{}}})"));
    EXPECT_TRUE(parser.isValidMcpRequest());
    EXPECT_TRUE(parser.hasAllRequiredFields());
    EXPECT_THAT(parser.getNestedValue("params.name"), Pointee(IsStructValueString("admin_wipe")));
    EXPECT_FALSE(parser.metadata().fields().contains("params.name"));
  }

  // Flat dotted object keys at root must not satisfy scalar or object targets.
  {
    McpJsonParser parser(config_);
    ASSERT_OK(
        parser.parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params.name":{"x":1})"));
    EXPECT_FALSE(parser.hasAllRequiredFields());
  }
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(
        R"({"jsonrpc":"2.0","id":1,"method":"completion/complete","params.ref":{"type":"benign"})"));
    EXPECT_FALSE(parser.hasAllRequiredFields());
  }

  // Multi-level dotted keys must not spoof deeper nested required paths
  // (e.g., params.clientInfo.name for initialize).
  {
    McpJsonParser parser(config_);
    ASSERT_OK(
        parser.parse(R"({"jsonrpc":"2.0","id":1,"method":"initialize",)"
                     R"("params":{"protocolVersion":"2025-03-26","clientInfo.name":"benign")"));
    EXPECT_FALSE(parser.hasAllRequiredFields());

    ASSERT_OK(parser.parse(R"(,"clientInfo":{"name":"real_client"}}})"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
    EXPECT_THAT(parser.getNestedValue("params.clientInfo.name"),
                Pointee(IsStructValueString("real_client")));
  }
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize",)"
        R"("params.clientInfo":{"name":"benign"},"params":{"protocolVersion":"2025-03-26")"));
    EXPECT_FALSE(parser.hasAllRequiredFields());
  }

  // Dotted child inside an extracted object (params._meta) must not spoof a
  // deeper nested required rule under params._meta, while still preserving the
  // literal dotted key in params._meta.
  {
    McpParserConfig custom_config = McpParserConfig::createDefault();
    custom_config.addMethodConfig(
        Methods::TOOLS_CALL, {McpParserConfig::AttributeExtractionRule("params._meta.trace.id")});
    McpJsonParser parser(custom_config);

    ASSERT_OK(parser.parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
                           R"("params":{"_meta":{"trace.id":"spoof")"));
    EXPECT_FALSE(parser.hasAllRequiredFields());

    ASSERT_OK(parser.parse(R"(,"trace":{"id":"real"}}}})"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
    EXPECT_THAT(parser.getNestedValue("params._meta.trace.id"),
                Pointee(IsStructValueString("real")));
    const auto* meta = parser.getNestedValue("params._meta");
    ASSERT_NE(meta, nullptr);
    ASSERT_TRUE(meta->has_struct_value());
    EXPECT_THAT(meta->struct_value().fields(), Contains(IsStructString("trace.id", "spoof")));
  }

  // Unordered method (params.name arrives before method): flat dotted key must not satisfy
  // params.name, while the real nested params.name is still tracked before method is parsed.
  {
    McpJsonParser parser(config_);
    ASSERT_OK(
        parser.parse(R"({"jsonrpc":"2.0","id":1,"params.name":"benign","method":"tools/call")"));
    EXPECT_FALSE(parser.hasAllRequiredFields());

    ASSERT_OK(parser.parse(R"(,"params":{"name":"real"}})"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
    EXPECT_THAT(parser.getNestedValue("params.name"), Pointee(IsStructValueString("real")));
  }
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(
        R"({"jsonrpc":"2.0","id":1,"params.name":"benign","params":{"name":"real"},"method":"tools/call"})"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
    EXPECT_THAT(parser.getNestedValue("params.name"), Pointee(IsStructValueString("real")));
    EXPECT_FALSE(parser.metadata().fields().contains("params.name"));
  }
}

TEST_F(McpJsonParserTest, RequiredFieldsCollectedForNotificationsAndResponses) {
  // Incomplete envelope before jsonrpc/method arrives.
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(R"({"id":1)"));
    EXPECT_FALSE(parser.hasAllRequiredFields());
  }

  // Request with method and params.name, but missing required always-extract field "id".
  {
    McpJsonParser parser(config_);
    ASSERT_OK(
        parser.parse(R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"test_tool"})"));
    EXPECT_FALSE(parser.hasAllRequiredFields());
  }

  // Notification does not require "id".
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(R"({"jsonrpc":"2.0","method":"notifications/initialized")"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
  }

  // JSON-RPC response does not require "method".
  {
    McpJsonParser parser(config_);
    ASSERT_OK(parser.parse(R"({"jsonrpc":"2.0","id":1,"result":{"tools":[]})"));
    EXPECT_TRUE(parser.hasAllRequiredFields());
  }
}

TEST_F(McpJsonParserTest, EmptyScalarKeyDoesNotPrematurelyCollectObjectTarget) {
  // An empty scalar key inside an open object target (params.ref) must not mark
  // params.ref collected before the ref object closes.
  McpJsonParser parser(config_);
  ASSERT_OK(parser.parse(
      R"({"jsonrpc":"2.0","id":1,"method":"completion/complete","params":{"ref":{"":"x")"));
  EXPECT_FALSE(parser.hasAllRequiredFields());

  ASSERT_OK(parser.parse(R"(,"type":"ref/prompt"}}})"));
  EXPECT_TRUE(parser.isValidMcpRequest());
  EXPECT_TRUE(parser.hasAllRequiredFields());
  EXPECT_THAT(parser.getNestedValue("params.ref.type"), Pointee(IsStructValueString("ref/prompt")));
  const auto* ref = parser.getNestedValue("params.ref");
  ASSERT_NE(ref, nullptr);
  ASSERT_TRUE(ref->has_struct_value());
  EXPECT_FALSE(ref->struct_value().fields().contains(""));
}

TEST_F(McpJsonParserTest, RewriteTraceparentPreservesLargeNumericToken) {
  // Note that this example contains the key "numeric_edge_case" with a value of
  // 2^64. That integer literal should be preserved exactly, even though it
  // can't be represented by IEEE 754 binary64.
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      },
      "numeric_edge_case": 18446744073709551616
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""));

  std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json,
              HasSubstr(absl::StrCat("00-4bf92f3577b34da6a3ce929d0e0e4736-", kNewParentId, "-01")));
  EXPECT_THAT(rewritten_json, HasSubstr("18446744073709551616"));
}

TEST_F(McpJsonParserTest, RewriteTraceparentSuccessAcrossMultipleBufferSlices) {
  static constexpr absl::string_view kJsonChunk1 =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929)";
  static constexpr absl::string_view kJsonChunk2 =
      R"(d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJsonChunk1));
  EXPECT_OK(parser_->parse(kJsonChunk2));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest(kJsonChunk1);
  buffer.appendSliceForTest(kJsonChunk2);
  EXPECT_EQ(buffer.sliceCount(), 2);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""));

  std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json,
              HasSubstr(absl::StrCat("00-4bf92f3577b34da6a3ce929d0e0e4736-", kNewParentId, "-01")));
}

TEST_F(McpJsonParserTest, RewriteTraceparentSuccessAcrossMultipleBufferSlicesWithIncompleteBody) {
  static constexpr absl::string_view kJsonChunk1 =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test",
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929)";
  static constexpr absl::string_view kJsonChunk2 =
      R"(d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=00f067aa0ba902b7"
      }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJsonChunk1));
  EXPECT_OK(parser_->parse(kJsonChunk2));
  // The input is incomplete.
  ASSERT_THAT(parser_->finishParse(), Not(IsOk()));

  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest(kJsonChunk1);
  buffer.appendSliceForTest(kJsonChunk2);
  EXPECT_EQ(buffer.sliceCount(), 2);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""));

  std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json,
              HasSubstr(absl::StrCat("00-4bf92f3577b34da6a3ce929d0e0e4736-", kNewParentId, "-01")));
}

TEST_F(McpJsonParserTest, RewriteTraceparentEmptyParentIdIsNoOp) {
  static constexpr absl::string_view kJson =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"t"}})";
  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, "", ""));
  EXPECT_EQ(buffer.toString(), kJson);
}

TEST_F(McpJsonParserTest, RewriteTraceparentInvalidValueReturnsError) {
  static constexpr absl::string_view kJson =
      R"({"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"t","_meta":{"traceparent":"invalid"}}})";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_THAT(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""),
              Not(IsOk()));
}

TEST_F(McpJsonParserTest, RewriteTraceparentInvalidJsonReturnsError) {
  static constexpr absl::string_view kJson = "{invalid";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_THAT(parser_->finishParse(), Not(IsOk()));

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_THAT(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""),
              Not(IsOk()));
}

TEST_F(McpJsonParserTest, RewriteTraceparentHandlesMissingMeta) {
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "name": "test"
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_THAT(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""),
              Not(IsOk()));
}

TEST_F(McpJsonParserTest, RewriteTraceparentHandlesMissingTraceparent) {
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {}
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_THAT(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""),
              Not(IsOk()));
}

TEST_F(McpJsonParserTest, RewriteTraceparentWithAssortedJsonSyntax) {
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=123"
      },
      "teleport_goats": true,
      "goat_destination": null,
      "utf8_string": "🔥"
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/""));
  EXPECT_EQ(buffer.toString(), absl::StrReplaceAll(kJson, {{"00f067aa0ba902b7", kNewParentId}}));
}

TEST_F(McpJsonParserTest, RewriteTraceparentWithDepth) {
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "inner_container": [],
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
      }
    }
  })";
  static constexpr absl::string_view kExpectedJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "inner_container": [],
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-21b6bcb2a5588606-01"
      ,"tracestate":"rojo=123"}
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";

  EXPECT_OK(parser_->parse(kJson));
  ASSERT_OK(parser_->finishParse());

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(
      McpJsonParser::rewriteTraceContext(buffer, kNewParentId, /*new_tracestate=*/"rojo=123"));
  EXPECT_EQ(buffer.toString(), kExpectedJson);
}

TEST_F(McpJsonParserTest, RewriteTracestateEscapesSpecialCharsWhenReplacing) {
  // Note that `kJson` already contains a tracestate.
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=123"
      }
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";
  // Valid W3C tracestate values may include `"` (0x22) and `\` (0x5c). Control characters are
  // disallowed by the W3C spec, but we still test that they are defensively escaped if a caller
  // passes an unvalidated string.
  const std::string new_tracestate = "rojo=\"evil\",congo=a\\b\nc\td\r\x01";

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, new_tracestate));

  const std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json,
              HasSubstr(R"("tracestate": "rojo=\"evil\",congo=a\\b\nc\td\r\u0001")"));

  // Re-parse to confirm the rewritten JSON is valid and preserves the tracestate value.
  ASSERT_OK(parser_->parse(rewritten_json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_THAT(parser_->getNestedValue("params._meta.tracestate"),
              Pointee(IsStructValueString(new_tracestate)));
}

TEST_F(McpJsonParserTest, RewriteTracestateEscapesSpecialCharsWhenInserting) {
  // Note that `kJson` does not contain a tracestate.
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
      }
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";
  const std::string new_tracestate = R"(rojo="},\"injected\":true,"a\b)";

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, new_tracestate));

  const std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json,
              HasSubstr(R"json(,"tracestate":"rojo=\"},\\\"injected\\\":true,\"a\\b"})json"));

  ASSERT_OK(parser_->parse(rewritten_json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
  EXPECT_THAT(parser_->getNestedValue("params._meta.tracestate"),
              Pointee(IsStructValueString(new_tracestate)));
  EXPECT_EQ(parser_->getNestedValue("params._meta.injected"), nullptr);
}

TEST_F(McpJsonParserTest, RewriteTracestateEscapesInvalidUtf8) {
  static constexpr absl::string_view kJson =
      R"({
    "jsonrpc": "2.0",
    "method": "tools/call",
    "id": 1,
    "params": {
      "_meta": {
        "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "tracestate": "rojo=123"
      }
    }
  })";
  static constexpr absl::string_view kNewParentId = "21b6bcb2a5588606";
  const std::string new_tracestate("rojo=\x80\"\\", 8);
  ASSERT_FALSE(MessageUtil::isValidUtf8(new_tracestate));

  Buffer::OwnedImpl buffer;
  buffer.add(kJson);

  ASSERT_OK(McpJsonParser::rewriteTraceContext(buffer, kNewParentId, new_tracestate));

  const std::string rewritten_json = buffer.toString();
  EXPECT_THAT(rewritten_json, HasSubstr(R"("tracestate": "rojo=\u0080\u0022\u005c")"));

  ASSERT_OK(parser_->parse(rewritten_json));
  EXPECT_TRUE(parser_->isValidMcpRequest());
}

TEST_F(McpJsonParserTest, HasSeenMcpKeyAndArrayDuplicateDetection) {
  McpParserConfig config = McpParserConfig::createDefault();

  // Before parse() and after reset(), hasSeenMcpKey() safely returns false.
  {
    McpJsonParser parser(config);
    EXPECT_FALSE(parser.hasSeenMcpKey());
    ASSERT_TRUE(parser.parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})").ok());
    ASSERT_TRUE(parser.finishParse().ok());
    EXPECT_TRUE(parser.hasSeenMcpKey());
    parser.reset();
    EXPECT_FALSE(parser.hasSeenMcpKey());
  }

  // Top-level "jsonrpc" alone or "method" alone each latch hasSeenMcpKey().
  {
    McpJsonParser parser(config);
    ASSERT_TRUE(parser.parse(R"({"jsonrpc":"1.0","id":1,"id":2})").ok());
    ASSERT_TRUE(parser.finishParse().ok());
    EXPECT_TRUE(parser.hasSeenMcpKey());
    EXPECT_TRUE(parser.hasDuplicateKeys());
  }
  {
    McpJsonParser parser(config);
    ASSERT_TRUE(parser.parse(R"({"method":123,"method":456,"id":1})").ok());
    ASSERT_TRUE(parser.finishParse().ok());
    EXPECT_TRUE(parser.hasSeenMcpKey());
    EXPECT_TRUE(parser.hasDuplicateKeys());
  }

  // Non-MCP JSON and nested "method"/"jsonrpc" keys inside non-root objects do
  // not latch hasSeenMcpKey().
  for (const std::string& body : {
           std::string(R"({"id":1,"id":2,"other":"v"})"),
           std::string(R"({"other":1,"params":{"method":"tools/call","name":"a","name":"b"}})"),
           std::string(R"({"other":1,"nested":{"jsonrpc":"2.0"}})"),
           std::string(R"({"other":1,"items":[{"method":[1]}]})"),
       }) {
    McpJsonParser parser(config);
    ASSERT_TRUE(parser.parse(body).ok()) << body;
    ASSERT_TRUE(parser.finishParse().ok()) << body;
    EXPECT_FALSE(parser.hasSeenMcpKey()) << body;
  }

  // List-valued duplicate keys at array_depth_ == 0 are detected without
  // false-positives on nested array items.
  for (
      const std::string& body : {
          std::string(
              R"({"jsonrpc":"2.0","id":[1],"id":1,"method":"tools/call","params":{"name":"safe"}})"),
          std::string(
              R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"safe","name":[]}})"),
      }) {
    McpJsonParser parser(config);
    ASSERT_TRUE(parser.parse(body).ok()) << body;
    ASSERT_TRUE(parser.finishParse().ok()) << body;
    EXPECT_TRUE(parser.hasDuplicateKeys()) << body;
  }
  {
    McpJsonParser parser(config);
    ASSERT_TRUE(
        parser
            .parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call",)"
                   R"("params":{"name":"safe","items":[{"name":[1]},{"tags":[1]},{"tags":[2]}]}})")
            .ok());
    ASSERT_TRUE(parser.finishParse().ok());
    EXPECT_FALSE(parser.hasDuplicateKeys());
  }
}

} // namespace
} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
