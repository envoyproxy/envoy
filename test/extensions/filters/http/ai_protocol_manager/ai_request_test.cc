#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "source/extensions/filters/http/ai_protocol_manager/ai_request.h"

#include "test/test_common/status_utility.h"

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

// The single-ownership contract the handoff queues rely on.
static_assert(!std::is_copy_constructible_v<AiRequest>);
static_assert(!std::is_copy_assignable_v<AiRequest>);
static_assert(!std::is_move_constructible_v<AiRequest>);
static_assert(!std::is_move_assignable_v<AiRequest>);

// json() hands out the stored document itself, so a filter's edit is what serialization
// later reads.
TEST(AiRequestTest, JsonAliasesTheIndex) {
  JsonWithExtBuf index;
  index.setJson(nlohmann::json{{"model", "gpt-4"}});
  AiRequest request(std::move(index));

  EXPECT_EQ(request.json()["model"], "gpt-4");

  request.json()["model"] = "gpt-4-turbo";
  EXPECT_EQ(request.request_index().json()["model"], "gpt-4-turbo");
  EXPECT_EQ(&request.json(), &request.request_index().json());

  const AiRequest& const_request = request;
  EXPECT_EQ(&const_request.json(), &request.json());
}

// A transcoding filter swaps the payload wholesale rather than editing fields.
TEST(AiRequestTest, AssigningJsonReplacesTheDocument) {
  JsonWithExtBuf index;
  index.setJson(nlohmann::json{{"model", "gpt-4"}, {"temperature", 0.5}});
  AiRequest request(std::move(index));

  request.json() = nlohmann::json{{"model", "claude-opus-4"}};

  EXPECT_EQ(request.json()["model"], "claude-opus-4");
  EXPECT_FALSE(request.request_index().json().contains("temperature"));
}

TEST(AiRequestTest, TakeRequestIndexHandsOverTheDocument) {
  JsonWithExtBuf index;
  index.setJson(nlohmann::json{{"model", "gpt-4"}});
  AiRequest request(std::move(index));

  JsonWithExtBuf taken = request.takeRequestIndex();
  EXPECT_EQ(taken.json()["model"], "gpt-4");
}

// Offloaded values reach a filter as reference nodes, not as bytes.
TEST(AiRequestTest, ExternalRefsSurviveTheWrapper) {
  const JsonWithExtBuf::ExternalRef ref{/*offset=*/64, /*length=*/4096};
  JsonWithExtBuf index;
  index.setJson(nlohmann::json{{"prompt", JsonWithExtBuf::makeExternalRef(ref)}});
  AiRequest request(std::move(index));

  const nlohmann::json& prompt = request.json()["prompt"];
  ASSERT_TRUE(JsonWithExtBuf::isExternalRef(prompt));
  const absl::StatusOr<JsonWithExtBuf::ExternalRef> decoded = JsonWithExtBuf::externalRef(prompt);
  ASSERT_OK(decoded);
  EXPECT_EQ(*decoded, ref);
}

// However many filters ask, the path is read once.
TEST(AiRequestTest, BindingReadRunsTheReaderOnce) {
  int runs = 0;
  JsonWithExtBuf index;
  index.setJson(nlohmann::json{{"max_tokens", 8}});
  AiRequest request(std::move(index), LLMProtocol::GeminiGenerateContent,
                    [&runs](LLMProtocol protocol, const nlohmann::json& body) {
                      ++runs;
                      EXPECT_EQ(protocol, LLMProtocol::GeminiGenerateContent);
                      EXPECT_EQ(body["max_tokens"], 8);
                      LlmBindingRead read;
                      read.model = "gemini-2.5-pro";
                      return std::make_optional(std::move(read));
                    });

  const std::optional<LlmBindingRead>& first = request.bindingRead();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->model, "gemini-2.5-pro");
  EXPECT_EQ(&request.bindingRead(), &first);
  EXPECT_EQ(runs, 1);
}

// Another protocol has other bindings, so its read is made afresh; a path that matched nothing is
// saved like any other read.
TEST(AiRequestTest, SetProtocolDropsTheSavedRead) {
  std::vector<LLMProtocol> asked;
  AiRequest request(JsonWithExtBuf(), LLMProtocol::Unspecified,
                    [&asked](LLMProtocol protocol, const nlohmann::json&) {
                      asked.push_back(protocol);
                      return std::optional<LlmBindingRead>();
                    });

  EXPECT_FALSE(request.bindingRead().has_value());
  request.setProtocol(LLMProtocol::Unspecified);
  EXPECT_FALSE(request.bindingRead().has_value());
  EXPECT_EQ(asked.size(), 1);

  request.setProtocol(LLMProtocol::AnthropicMessages);
  EXPECT_FALSE(request.bindingRead().has_value());
  ASSERT_EQ(asked.size(), 2);
  EXPECT_EQ(asked[1], LLMProtocol::AnthropicMessages);
}

// A request built without a reader, as most tests build one, reads nothing.
TEST(AiRequestTest, BindingReadIsEmptyWithoutAReader) {
  AiRequest request{JsonWithExtBuf()};
  EXPECT_FALSE(request.bindingRead().has_value());
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
