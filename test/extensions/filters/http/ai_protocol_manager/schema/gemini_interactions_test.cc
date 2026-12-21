#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/schema/gemini_interactions.h"

#include "test/test_common/status_utility.h"

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace GeminiInteractions {
namespace {

using StatusHelpers::HasStatus;
using StatusHelpers::HasStatusCode;
using StatusHelpers::IsOk;
using testing::HasSubstr;

absl::Status validate(absl::string_view payload) {
  return createPayloadSchema().validateRequest(nlohmann::json::parse(payload));
}

TEST(GeminiInteractionsTest, AcceptsEveryInputForm) {
  for (const absl::string_view payload : {
           R"({"model":"gemini-3.8-flash","input":"Hello"})",
           R"({"model":"gemini-3.8-flash","input":{"type":"text","text":"Hello"}})",
           R"({"model":"gemini-3.8-flash","input":[
                {"type":"text","text":"What is in this image?"},
                {"type":"image","mime_type":"image/png","data":"iVBORw0KGgo="}]})",
           R"({"model":"gemini-3.8-flash","input":[
                {"type":"user_input","content":[{"type":"text","text":"Hello"}]}]})",
           R"({"model":"gemini-3.8-flash","input":[{"type":"user_input","content":"Hello"}]})",
           R"({"model":"gemini-3.8-flash","input":[{"role":"user","content":"Hello"}]})",
           R"({"model":"gemini-3.8-flash","input":[
                {"role":"user","content":[{"type":"text","text":"Hello"}]}]})",
       }) {
    EXPECT_THAT(validate(payload), IsOk()) << payload;
  }
}

TEST(GeminiInteractionsTest, ASingleObjectInputIsAContentBlock) {
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","input":
                           {"type":"image","mime_type":"image/png","data":"iVBORw0KGgo="}})"),
              IsOk());
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","input":{"role":"user","content":"Hello"}})"),
              HasStatus(absl::StatusCode::kInvalidArgument,
                        HasSubstr("missing required field: input.type")));
}

// The developer guide sends `function_result.result` as an object.
TEST(GeminiInteractionsTest, AcceptsAFullRequest) {
  EXPECT_THAT(validate(R"({
    "model": "gemini-3.8-flash",
    "input": [{"type": "function_result", "call_id": "fc_1", "name": "get_stock_price",
               "result": {"price": 175.5}}],
    "previous_interaction_id": "int_1",
    "system_instruction": "Be concise.",
    "tools": [{"type": "function", "name": "get_stock_price", "description": "Gets a price.",
               "parameters": {"type": "object"}},
              {"type": "google_search"}],
    "generation_config": {"temperature": 0.7, "top_p": 0.95, "seed": 42,
                          "max_output_tokens": 1024, "stop_sequences": ["END"],
                          "thinking_level": "low", "tool_choice": "auto"},
    "response_format": {"type": "text"},
    "stream": true,
    "store": false,
    "background": false
  })"),
              IsOk());
}

// A request with a `continuation_token` omits `input`.
TEST(GeminiInteractionsTest, AContinuationNeedsNoInput) {
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","previous_interaction_id":"int_1",
                           "continuation_token":"token"})"),
              IsOk());
}

TEST(GeminiInteractionsTest, AcceptsARequestWithoutInput) {
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash"})"), IsOk());
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","input":null})"), IsOk());
}

TEST(GeminiInteractionsTest, RejectsARequestWithoutAModelOrAnAgent) {
  for (const absl::string_view payload : {
           R"({"input":"Hello"})",
           R"({"model":null,"input":"Hello"})",
       }) {
    EXPECT_THAT(validate(payload), HasStatus(absl::StatusCode::kInvalidArgument,
                                             "missing required field: model or agent"))
        << payload;
  }
  EXPECT_THAT(validate(R"({"agent":"deep-research-preview-04-2026","input":"Hello"})"), IsOk());
}

// A request binding may carry the model in the path, which then counts as set.
TEST(GeminiInteractionsTest, AcceptsAModelSuppliedByThePath) {
  constexpr absl::string_view supplied[] = {"model"};
  EXPECT_THAT(createPayloadSchema().validateRequest(nlohmann::json::parse(R"({"input":"Hello"})"),
                                                    supplied),
              IsOk());
}

// A model in the path excludes an agent and an agent's config, as one in the body does.
TEST(GeminiInteractionsTest, AModelSuppliedByThePathExcludesAnAgent) {
  constexpr absl::string_view supplied[] = {"model"};
  const auto validate_with_path_model = [&supplied](absl::string_view payload) {
    return createPayloadSchema().validateRequest(nlohmann::json::parse(payload), supplied);
  };
  EXPECT_THAT(
      validate_with_path_model(R"({"agent":"deep-research-preview-04-2026","input":"Hello"})"),
      HasStatus(absl::StatusCode::kInvalidArgument,
                HasSubstr("mutually exclusive fields: model, agent")));
  EXPECT_THAT(
      validate_with_path_model(R"({"input":"Hello","agent_config":{"type":"deep-research"}})"),
      HasStatus(absl::StatusCode::kInvalidArgument,
                HasSubstr("mutually exclusive fields: model, agent_config")));
  EXPECT_THAT(validate_with_path_model(R"({"input":"Hello","generation_config":{}})"), IsOk());
}

TEST(GeminiInteractionsTest, RejectsFieldsOfTheWrongType) {
  for (const absl::string_view payload : {
           R"({"model":7,"input":"Hello"})",
           R"({"model":"m","input":7})",
           R"({"model":"m","input":[{"text":"no type or role"}]})",
           R"({"model":"m","input":[{"role":7,"content":"Hello"}]})",
           R"({"model":"m","input":[{"type":"user_input","content":[{"type":"text","text":7}]}]})",
           R"({"model":"m","input":"Hello","stream":"yes"})",
           R"({"model":"m","input":"Hello","tools":[{"name":"no type"}]})",
           R"({"model":"m","input":"Hello","generation_config":"low"})",
       }) {
    EXPECT_THAT(validate(payload), HasStatusCode(absl::StatusCode::kInvalidArgument)) << payload;
  }
}

TEST(GeminiInteractionsTest, RejectsAModelAndAnAgentTogether) {
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","agent":"deep-research-preview-04-2026",
                   "input":"Hello"})"),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("mutually exclusive")));
  EXPECT_THAT(validate(R"({"agent":"deep-research-preview-04-2026","input":"Hello",
                           "generation_config":{},"agent_config":{"type":"deep-research"}})"),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("mutually exclusive")));
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","input":"Hello",
                           "agent_config":{"type":"deep-research"}})"),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("mutually exclusive")));
  EXPECT_THAT(validate(R"({"agent":"deep-research-preview-04-2026","input":"Hello",
                           "generation_config":{}})"),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("mutually exclusive")));
}

TEST(GeminiInteractionsTest, AcceptsUnknownAndNullFields) {
  EXPECT_THAT(validate(R"({"model":"gemini-3.8-flash","input":"Hello","service_tier":"flex",
                           "generation_config":{"max_output_tokens":"64"},
                           "tools":null,"stream":null})"),
              IsOk());
}

TEST(GeminiInteractionsTest, OnlyContentFieldsMayBeOffloaded) {
  const nlohmann::json offloaded =
      JsonWithExtBuf::makeExternalRef(JsonWithExtBuf::ExternalRef{9, 2000});
  EXPECT_THAT(
      createPayloadSchema().validateRequest(nlohmann::json{
          {"model", "gemini-3.8-flash"},
          {"system_instruction", offloaded},
          {"input",
           {{{"type", "user_input"}, {"content", {{{"type", "text"}, {"text", offloaded}}}}}}}}),
      IsOk());
  EXPECT_THAT(createPayloadSchema().validateRequest(nlohmann::json{
                  {"model", "gemini-3.8-flash"},
                  {"input", nlohmann::json::array({{{"role", "user"}, {"content", offloaded}}})}}),
              IsOk());
  EXPECT_THAT(createPayloadSchema().validateRequest(
                  nlohmann::json{{"model", offloaded}, {"input", "Hello"}}),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("cannot be offloaded")));
}

} // namespace
} // namespace GeminiInteractions
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
