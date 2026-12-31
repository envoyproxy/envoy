#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "source/extensions/filters/http/ai_protocol_manager/api_bindings.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_readers.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/http/ai_filters/request_info/extractor.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RequestInfo {
namespace {

using HttpFilters::AiProtocolManager::JsonWithExtBuf;
using HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr;
using HttpFilters::AiProtocolManager::LlmBindingMatch;
using HttpFilters::AiProtocolManager::LlmBindingRead;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::llmProtocolName;
using HttpFilters::AiProtocolManager::matchClientPath;
using HttpFilters::AiProtocolManager::MaxStringValueSize;
using HttpFilters::AiProtocolManager::readMatchedBinding;

nlohmann::json parse(const std::string& json) {
  nlohmann::json result = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
  EXPECT_FALSE(result.is_discarded()) << json;
  return result;
}

// What `AiRequest::bindingRead()` hands the filter: the path matched, then read against the body.
std::optional<LlmBindingRead> readPath(LLMProtocol protocol,
                                       const LlmBindingConstSharedPtr& binding,
                                       absl::string_view path, const nlohmann::json& json) {
  const std::optional<LlmBindingMatch> match = matchClientPath(protocol, binding, path);
  return match.has_value() ? std::make_optional(readMatchedBinding(*match, json)) : std::nullopt;
}

// As the filter reads: the path under the API's own bindings, then the body.
RequestAttributes extractJson(LLMProtocol protocol, const nlohmann::json& json,
                              absl::string_view path = "/v1/chat/completions") {
  return extractRequestAttributes(protocol, json, readPath(protocol, nullptr, path, json));
}

RequestAttributes extract(LLMProtocol protocol, const std::string& json,
                          absl::string_view path = "/v1/chat/completions") {
  return extractJson(protocol, parse(json), path);
}

TEST(RequestInfoExtractorTest, OpenAiChatCompletions) {
  const RequestAttributes attrs = extract(LLMProtocol::OpenAiChatCompletions,
                                          R"({"model":"gpt-4o","stream":true,"max_tokens":128,
          "messages":[{"role":"user","content":"hi"},{"role":"assistant","content":"yo"}],
          "tools":[{"type":"function","function":{"name":"f"}}]})");
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(attrs.model, "gpt-4o");
  EXPECT_EQ(attrs.stream, true);
  EXPECT_EQ(attrs.max_output_tokens, 128u);
  EXPECT_EQ(attrs.message_count, 2u);
  EXPECT_EQ(attrs.tool_count, 1u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OpenAiChatCompletionsPrefersMaxCompletionTokens) {
  EXPECT_EQ(extract(LLMProtocol::OpenAiChatCompletions,
                    R"({"max_completion_tokens":64,"max_tokens":128})")
                .max_output_tokens,
            64u);
  EXPECT_EQ(extract(LLMProtocol::OpenAiChatCompletions, R"({"max_tokens":128})").max_output_tokens,
            128u);
}

TEST(RequestInfoExtractorTest, OpenAiResponses) {
  const RequestAttributes attrs = extract(LLMProtocol::OpenAiResponses,
                                          R"({"model":"gpt-5","stream":false,"max_output_tokens":50,
          "input":[{"role":"user","content":"a"},{"role":"user","content":"b"},
                   {"role":"user","content":"c"}],
          "tools":[{"type":"web_search"},{"type":"function","name":"f"}]})",
                                          "/v1/responses");
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::OpenAiResponses);
  EXPECT_EQ(attrs.model, "gpt-5");
  EXPECT_EQ(attrs.stream, false);
  EXPECT_EQ(attrs.max_output_tokens, 50u);
  EXPECT_EQ(attrs.message_count, 3u);
  EXPECT_EQ(attrs.tool_count, 2u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OpenAiResponsesStringInputIsOneMessage) {
  const RequestAttributes attrs =
      extract(LLMProtocol::OpenAiResponses, R"({"model":"gpt-5","input":"hello"})");
  EXPECT_EQ(attrs.message_count, 1u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OpenAiResponsesOffloadedStringInputIsOneMessage) {
  nlohmann::json json = parse(R"({"model":"gpt-5"})");
  json["input"] = JsonWithExtBuf::makeExternalRef(JsonWithExtBuf::ExternalRef{10, 2000});
  const RequestAttributes attrs = extractJson(LLMProtocol::OpenAiResponses, json, "/v1/responses");
  EXPECT_EQ(attrs.message_count, 1u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, AnthropicMessages) {
  const RequestAttributes attrs =
      extract(LLMProtocol::AnthropicMessages,
              R"({"model":"claude-opus-5","max_tokens":1024,"stream":true,"system":"be nice",
          "messages":[{"role":"user","content":"hi"}],
          "tools":[{"name":"t","input_schema":{"type":"object"}}]})",
              "/v1/messages");
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::AnthropicMessages);
  EXPECT_EQ(attrs.model, "claude-opus-5");
  EXPECT_EQ(attrs.stream, true);
  EXPECT_EQ(attrs.max_output_tokens, 1024u);
  EXPECT_EQ(attrs.message_count, 1u);
  EXPECT_EQ(attrs.tool_count, 1u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiReadsTargetAndGenerationConfig) {
  const RequestAttributes attrs =
      extract(LLMProtocol::GeminiGenerateContent,
              R"({"contents":[{"role":"user","parts":[{"text":"hi"}]},
                      {"role":"model","parts":[{"text":"yo"}]}],
          "generationConfig":{"maxOutputTokens":64},
          "tools":[{"functionDeclarations":[]}]})",
              "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse");
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::GeminiGenerateContent);
  EXPECT_EQ(attrs.model, "gemini-2.5-pro");
  EXPECT_EQ(attrs.stream, true);
  EXPECT_EQ(attrs.max_output_tokens, 64u);
  EXPECT_EQ(attrs.message_count, 2u);
  EXPECT_EQ(attrs.tool_count, 1u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiAcceptsSnakeCaseAndVertexTarget) {
  const RequestAttributes attrs =
      extract(LLMProtocol::GeminiGenerateContent,
              R"({"contents":[],"generation_config":{"max_output_tokens":32}})",
              "/v1/projects/p/locations/us-central1/publishers/google/models/"
              "gemini-2.5-flash:generateContent");
  EXPECT_EQ(attrs.model, "gemini-2.5-flash");
  EXPECT_EQ(attrs.stream, false);
  EXPECT_EQ(attrs.max_output_tokens, 32u);
  EXPECT_EQ(attrs.message_count, 0u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiAcceptsStringMaxOutputTokens) {
  const RequestAttributes attrs = extract(LLMProtocol::GeminiGenerateContent,
                                          R"({"generationConfig":{"maxOutputTokens":"256"}})");
  EXPECT_EQ(attrs.max_output_tokens, 256u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiRejectsInvalidStringMaxOutputTokens) {
  const RequestAttributes attrs = extract(LLMProtocol::GeminiGenerateContent,
                                          R"({"generationConfig":{"maxOutputTokens":"lots"}})");
  EXPECT_FALSE(attrs.max_output_tokens.has_value());
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiIgnoresUnrecognizedTarget) {
  for (const absl::string_view path :
       {"/v1beta/models/gemini-2.5-pro:countTokens", "/v1beta/gemini-2.5-pro:generateContent",
        "/v1beta/models/gemini-2.5-pro", "/v1beta/models/:generateContent", "/"}) {
    const RequestAttributes attrs = extract(LLMProtocol::GeminiGenerateContent, "{}", path);
    EXPECT_TRUE(attrs.model.empty()) << path;
    EXPECT_FALSE(attrs.stream.has_value()) << path;
    EXPECT_FALSE(attrs.malformed) << path;
  }
}

TEST(RequestInfoExtractorTest, GeminiOversizedPathModelFlagsAndKeepsStream) {
  const RequestAttributes attrs = extract(
      LLMProtocol::GeminiGenerateContent, "{}",
      "/v1beta/models/" + std::string(MaxStringValueSize + 1, 'm') + ":streamGenerateContent");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_EQ(attrs.stream, true);
  EXPECT_TRUE(attrs.malformed);
}

// The path decides the model, so the body's must not leak when the path's is too long.
TEST(RequestInfoExtractorTest, GeminiOversizedPathModelDropsBodyModel) {
  const RequestAttributes attrs =
      extract(LLMProtocol::GeminiGenerateContent, R"({"model":"from-body"})",
              "/v1beta/models/" + std::string(MaxStringValueSize + 1, 'm') + ":generateContent");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_EQ(attrs.stream, false);
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiReadsTheTargetUnderAnyApiVersion) {
  const RequestAttributes attrs = extract(LLMProtocol::GeminiGenerateContent, "{}",
                                          "/v1/models/gemini-2.5-pro:generateContent");
  EXPECT_EQ(attrs.model, "gemini-2.5-pro");
  EXPECT_EQ(attrs.stream, false);
}

// Vertex AI express mode nests the methods under a publisher with no project or location.
TEST(RequestInfoExtractorTest, GeminiReadsTheVertexExpressTarget) {
  const RequestAttributes attrs =
      extract(LLMProtocol::GeminiGenerateContent, "{}",
              "/v1/publishers/google/models/gemini-2.5-flash:streamGenerateContent");
  EXPECT_EQ(attrs.model, "gemini-2.5-flash");
  EXPECT_EQ(attrs.stream, true);
  EXPECT_FALSE(attrs.malformed);
}

// A gateway prefix is not one of the API's layouts, so the route's binding must name it.
TEST(RequestInfoExtractorTest, GeminiUnderAPrefixReadsOnlyWithABinding) {
  constexpr absl::string_view path = "/gemini/v1beta/models/gemini-2.5-pro:generateContent";
  const nlohmann::json json = nlohmann::json::object();
  const RequestAttributes unbound = extractJson(LLMProtocol::GeminiGenerateContent, json, path);
  EXPECT_TRUE(unbound.model.empty());
  EXPECT_FALSE(unbound.stream.has_value());
  EXPECT_FALSE(unbound.malformed);

  const absl::StatusOr<HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr> binding =
      HttpFilters::AiProtocolManager::LlmBinding::parse(
          "/gemini/{version}/models/{model}:{generateContent|streamGenerateContent?alt=sse}");
  ASSERT_TRUE(binding.ok());
  const std::optional<LlmBindingRead> arrived =
      readPath(LLMProtocol::GeminiGenerateContent, *binding, path, json);
  ASSERT_TRUE(arrived.has_value());
  const RequestAttributes bound =
      extractRequestAttributes(LLMProtocol::GeminiGenerateContent, json, arrived);
  EXPECT_EQ(bound.model, "gemini-2.5-pro");
  EXPECT_EQ(bound.stream, false);
  EXPECT_FALSE(bound.malformed);
}

// Claude on Vertex AI names the model in the path and leaves `stream` to the body unless the
// path's spelling says otherwise.
TEST(RequestInfoExtractorTest, AnthropicReadsTheVertexTarget) {
  constexpr absl::string_view path =
      "/v1/projects/p/locations/us-east5/publishers/anthropic/models/claude-opus-5@20251001";
  RequestAttributes attrs =
      extract(LLMProtocol::AnthropicMessages,
              R"({"anthropic_version":"vertex-2023-10-16","max_tokens":64,"messages":[]})",
              absl::StrCat(path, ":rawPredict"));
  EXPECT_EQ(attrs.model, "claude-opus-5@20251001");
  EXPECT_FALSE(attrs.stream.has_value());
  EXPECT_EQ(attrs.max_output_tokens, 64u);
  EXPECT_FALSE(attrs.malformed);

  attrs = extract(LLMProtocol::AnthropicMessages, R"({"max_tokens":64})",
                  absl::StrCat(path, ":streamRawPredict"));
  EXPECT_EQ(attrs.model, "claude-opus-5@20251001");
  EXPECT_EQ(attrs.stream, true);

  // Vertex AI takes the model from the path alone, so the path wins over a body that names one.
  attrs = extract(LLMProtocol::AnthropicMessages, R"({"model":"from-body","stream":false})",
                  absl::StrCat(path, ":streamRawPredict"));
  EXPECT_EQ(attrs.model, "claude-opus-5@20251001");
  EXPECT_EQ(attrs.stream, false); // The body named it.
}

// A route's binding stands in for the API's: the extractor reads whatever it was given.
TEST(RequestInfoExtractorTest, ReadsTheGivenBinding) {
  const absl::StatusOr<HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr> gateway =
      HttpFilters::AiProtocolManager::LlmBinding::parse("/gw/{model}/{chat|chat-stream}");
  ASSERT_TRUE(gateway.ok());
  const nlohmann::json json = parse(R"({"model":"from-body"})");
  std::optional<LlmBindingRead> arrived =
      readPath(LLMProtocol::OpenAiChatCompletions, *gateway, "/gw/gpt-4o/chat-stream", json);
  ASSERT_TRUE(arrived.has_value());
  RequestAttributes attrs =
      extractRequestAttributes(LLMProtocol::OpenAiChatCompletions, json, arrived);
  EXPECT_EQ(attrs.model, "from-body"); // The binding keeps `model` in the body.
  EXPECT_EQ(attrs.stream, true);       // The path named it; the body did not.
  attrs = extractRequestAttributes(LLMProtocol::OpenAiChatCompletions, json, std::nullopt);
  EXPECT_FALSE(attrs.stream.has_value());
}

TEST(RequestInfoExtractorTest, UnspecifiedReadsSharedAttributesOnly) {
  const RequestAttributes attrs = extract(LLMProtocol::Unspecified,
                                          R"({"model":"m","stream":false,"max_tokens":5,
          "response_format":{"type":"json_object"},
          "messages":[{"role":"user","content":"hi"}],"tools":[]})");
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::Unspecified);
  EXPECT_EQ(attrs.model, "m");
  EXPECT_EQ(attrs.stream, false);
  EXPECT_FALSE(attrs.max_output_tokens.has_value());
  EXPECT_FALSE(attrs.message_count.has_value());
  EXPECT_FALSE(attrs.tool_count.has_value());
  EXPECT_TRUE(attrs.output_type.empty());
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, GeminiInteractionsReadsModelAndStream) {
  constexpr absl::string_view path = "/v1beta/interactions";
  RequestAttributes attrs =
      extract(LLMProtocol::GeminiInteractions,
              R"({"model":"gemini-3.8-flash","stream":true,"input":"hi"})", path);
  EXPECT_EQ(attrs.llm_protocol, LLMProtocol::GeminiInteractions);
  EXPECT_EQ(attrs.model, "gemini-3.8-flash");
  EXPECT_EQ(attrs.stream, true);
  EXPECT_FALSE(attrs.malformed);

  // A request for an agent leaves `model` out, or null.
  for (const std::string& payload : std::vector<std::string>{
           R"({"agent":"deep-research","stream":false,"input":"hi"})",
           R"({"model":null,"agent":"deep-research","stream":false,"input":"hi"})",
       }) {
    attrs = extract(LLMProtocol::GeminiInteractions, payload, path);
    EXPECT_TRUE(attrs.model.empty()) << payload;
    EXPECT_EQ(attrs.stream, false) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, AbsentAttributesStayAbsent) {
  for (const LLMProtocol protocol :
       {LLMProtocol::Unspecified, LLMProtocol::OpenAiChatCompletions, LLMProtocol::OpenAiResponses,
        LLMProtocol::AnthropicMessages, LLMProtocol::GeminiGenerateContent}) {
    const RequestAttributes attrs = extract(protocol, "{}", "/");
    EXPECT_EQ(attrs.llm_protocol, protocol);
    EXPECT_TRUE(attrs.model.empty()) << llmProtocolName(protocol);
    EXPECT_FALSE(attrs.stream.has_value()) << llmProtocolName(protocol);
    EXPECT_FALSE(attrs.max_output_tokens.has_value()) << llmProtocolName(protocol);
    EXPECT_FALSE(attrs.message_count.has_value()) << llmProtocolName(protocol);
    EXPECT_FALSE(attrs.tool_count.has_value()) << llmProtocolName(protocol);
    EXPECT_TRUE(attrs.output_type.empty()) << llmProtocolName(protocol);
    EXPECT_FALSE(attrs.malformed) << llmProtocolName(protocol);
  }
}

TEST(RequestInfoExtractorTest, NullAttributesReadAsAbsent) {
  const RequestAttributes attrs =
      extract(LLMProtocol::OpenAiChatCompletions,
              R"({"model":"gpt-4o","stream":null,"max_tokens":null,"max_completion_tokens":null,
          "tools":null,"messages":[]})");
  EXPECT_EQ(attrs.model, "gpt-4o");
  EXPECT_FALSE(attrs.stream.has_value());
  EXPECT_FALSE(attrs.max_output_tokens.has_value());
  EXPECT_FALSE(attrs.tool_count.has_value());
  EXPECT_EQ(attrs.message_count, 0u);
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, UnusableAttributesReadAsAbsentAndFlag) {
  const RequestAttributes attrs =
      extract(LLMProtocol::OpenAiChatCompletions,
              R"({"model":42,"stream":"yes","max_tokens":-1,"messages":"nope","tools":{}})");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_FALSE(attrs.stream.has_value());
  EXPECT_FALSE(attrs.max_output_tokens.has_value());
  EXPECT_FALSE(attrs.message_count.has_value());
  EXPECT_FALSE(attrs.tool_count.has_value());
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OneUnusableAttributeKeepsTheRest) {
  const RequestAttributes attrs =
      extract(LLMProtocol::AnthropicMessages,
              R"({"model":"claude-opus-5","max_tokens":"lots","messages":[{"role":"user"}]})",
              "/v1/messages");
  EXPECT_EQ(attrs.model, "claude-opus-5");
  EXPECT_FALSE(attrs.max_output_tokens.has_value());
  EXPECT_EQ(attrs.message_count, 1u);
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OffloadedModelReadsAsAbsentAndFlags) {
  nlohmann::json json = parse(R"({"messages":[]})");
  json["model"] = JsonWithExtBuf::makeExternalRef(JsonWithExtBuf::ExternalRef{10, 20});
  const RequestAttributes attrs = extractJson(LLMProtocol::AnthropicMessages, json, "/v1/messages");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_EQ(attrs.message_count, 0u);
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OversizedModelReadsAsAbsentAndFlags) {
  const RequestAttributes attrs =
      extract(LLMProtocol::OpenAiChatCompletions,
              R"({"model":")" + std::string(MaxStringValueSize + 1, 'm') + R"("})");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_TRUE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, EmptyModelReadsAsAbsentWithoutFlag) {
  const RequestAttributes attrs = extract(LLMProtocol::OpenAiChatCompletions, R"({"model":""})");
  EXPECT_TRUE(attrs.model.empty());
  EXPECT_FALSE(attrs.malformed);
}

TEST(RequestInfoExtractorTest, OpenAiChatCompletionsOutputTypeFromResponseFormat) {
  for (const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
           {R"({"response_format":{"type":"json_object"}})", "json"},
           {R"({"response_format":{"type":"json_schema","json_schema":{"name":"s"}}})", "json"},
           {R"({"response_format":{"type":"JSON_SCHEMA"}})", "json"},
           {R"({"response_format":{"type":"text"}})", "text"},
       }) {
    const RequestAttributes attrs = extract(LLMProtocol::OpenAiChatCompletions, payload);
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, OpenAiChatCompletionsOutputTypeFromModalitiesAndPrecedence) {
  for (const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
           {R"({"modalities":["text"]})", "text"},
           {R"({"modalities":["audio"]})", "speech"},
           {R"({"modalities":["text","audio"]})", "speech"},
           {R"({"modalities":["image"]})", "image"},
           {R"({"modalities":["text","audio","image"]})", "image"},
           {R"({"modalities":["text"],"response_format":{"type":"json_object"}})", "json"},
           {R"({"modalities":["text","audio"],"response_format":{"type":"text"}})", "speech"},
       }) {
    const RequestAttributes attrs = extract(LLMProtocol::OpenAiChatCompletions, payload);
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, OpenAiResponsesOutputType) {
  for (const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
           {R"({"text":{"format":{"type":"json_schema","name":"s"}}})", "json"},
           {R"({"text":{"format":{"type":"json_object"}}})", "json"},
           {R"({"text":{"format":{"type":"text"}}})", "text"},
           {R"({"text":{"verbosity":"low"}})", ""},
       }) {
    const RequestAttributes attrs = extract(LLMProtocol::OpenAiResponses, payload, "/v1/responses");
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, AnthropicMessagesOutputType) {
  for (
      const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
          {R"({"output_config":{"format":{"type":"json_schema","schema":{}}}})", "json"},
          {R"({"output_config":{"format":{"type":"text"}}})", "text"},
          {R"({"output_format":{"type":"json_schema","schema":{}}})", "json"},
          {R"({"output_config":{"format":{"type":"text"}},"output_format":{"type":"json_schema"}})",
           "text"},
          {R"({"output_config":{"effort":"high"}})", ""},
          {R"({"output_config":{"effort":"high"},"output_format":{"type":"json_schema"}})", "json"},
          {R"({"output_config":{"format":{"type":"xml"}},"output_format":{"type":"json_schema"}})",
           ""},
      }) {
    const RequestAttributes attrs =
        extract(LLMProtocol::AnthropicMessages, payload, "/v1/messages");
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, GeminiOutputTypeFromMimeType) {
  for (
      const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
          {R"({"generationConfig":{"responseMimeType":"application/json"}})", "json"},
          {R"({"generationConfig":{"responseMimeType":"application/json; charset=utf-8"}})",
           "json"},
          {R"({"generationConfig":{"responseMimeType":"APPLICATION/VND.API+JSON"}})", "json"},
          {R"({"generationConfig":{"responseMimeType":"image/png"}})", "image"},
          {R"({"generationConfig":{"responseMimeType":"audio/mpeg"}})", "speech"},
          {R"({"generationConfig":{"responseMimeType":"text/plain"}})", "text"},
          {R"({"generationConfig":{"responseMimeType":"text/x.enum"}})", "text"},
          {R"({"generation_config":{"response_mime_type":"application/json"}})", "json"},
          {R"({"generationConfig":{"responseMimeType":"application/json","response_mime_type":"text/plain"}})",
           "json"},
      }) {
    const RequestAttributes attrs =
        extract(LLMProtocol::GeminiGenerateContent, payload, "/v1beta/models/g:generateContent");
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, GeminiOutputTypeFromModalitiesAndPrecedence) {
  for (
      const auto& [payload, expected] : std::vector<std::pair<std::string, std::string>>{
          {R"({"generationConfig":{"responseModalities":["TEXT"]}})", "text"},
          {R"({"generationConfig":{"responseModalities":["TEXT","IMAGE"]}})", "image"},
          {R"({"generationConfig":{"responseModalities":["AUDIO"]}})", "speech"},
          {R"({"generationConfig":{"responseModalities":[1]}})", "text"},
          {R"({"generationConfig":{"responseModalities":[2]}})", "image"},
          {R"({"generationConfig":{"responseModalities":[3]}})", "speech"},
          {R"({"generationConfig":{"responseModalities":[2.0]}})", "image"},
          {R"({"generationConfig":{"responseModalities":[0]}})", ""},
          {R"({"generation_config":{"response_modalities":["IMAGE"]}})", "image"},
          {R"({"generationConfig":{"responseModalities":["TEXT"],"responseMimeType":"application/json"}})",
           "json"},
          {R"({"generationConfig":{"responseModalities":["TEXT","IMAGE"],"responseMimeType":"text/plain"}})",
           "image"},
      }) {
    const RequestAttributes attrs =
        extract(LLMProtocol::GeminiGenerateContent, payload, "/v1beta/models/g:generateContent");
    EXPECT_EQ(attrs.output_type, expected) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, NullOutputTypeFieldsReadAsAbsent) {
  for (const auto& [protocol, payload] : std::vector<std::pair<LLMProtocol, std::string>>{
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":null,"modalities":null})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":{"type":null}})"},
           {LLMProtocol::OpenAiResponses, R"({"text":null})"},
           {LLMProtocol::OpenAiResponses, R"({"text":{"format":null}})"},
           {LLMProtocol::AnthropicMessages, R"({"output_config":null,"output_format":null})"},
           {LLMProtocol::AnthropicMessages, R"({"output_config":{"format":null}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":null,"responseModalities":null}})"},
       }) {
    const RequestAttributes attrs = extract(protocol, payload);
    EXPECT_TRUE(attrs.output_type.empty()) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, UnrecognizedOutputTypeReadsAsAbsentWithoutFlag) {
  for (const auto& [protocol, payload] : std::vector<std::pair<LLMProtocol, std::string>>{
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":{"type":"xml"}})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":{"type":""}})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"modalities":["video"]})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"modalities":["speech"]})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"application/octet-stream"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"image/"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"audio/"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"text/"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"/json"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"+json"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"foo+json"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"application/+json"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"image/png/extra"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"image/ png"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"text /plain"}})"},
           {LLMProtocol::GeminiGenerateContent,
            // Split the slash and asterisk so the spell checker does not start a block comment.
            R"({"generationConfig":{"responseMimeType":"image/)"
            R"(*"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseMimeType":"; charset=utf-8"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":["VIDEO"]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[4]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[2147483647]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[2147483647.0]}})"},
       }) {
    const RequestAttributes attrs = extract(protocol, payload);
    EXPECT_TRUE(attrs.output_type.empty()) << payload;
    EXPECT_FALSE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, MalformedOutputTypeFieldsReadAsAbsentAndFlag) {
  const std::string oversized(MaxStringValueSize + 1, 'a');
  for (const auto& [protocol, payload] : std::vector<std::pair<LLMProtocol, std::string>>{
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":"json"})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"response_format":{"type":42}})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"modalities":"audio"})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"modalities":[123]})"},
           {LLMProtocol::OpenAiChatCompletions, R"({"modalities":[")" + oversized + R"("]})"},
           {LLMProtocol::OpenAiResponses, R"({"text":"plain"})"},
           {LLMProtocol::OpenAiResponses, R"({"text":{"format":42}})"},
           {LLMProtocol::OpenAiResponses, R"({"text":{"format":{"type":true}}})"},
           {LLMProtocol::AnthropicMessages, R"({"output_config":"json"})"},
           {LLMProtocol::AnthropicMessages, R"({"output_config":{"format":[]}})"},
           {LLMProtocol::AnthropicMessages,
            R"({"output_config":{"format":{"type":42}},"output_format":{"type":"json_schema"}})"},
           {LLMProtocol::AnthropicMessages, R"({"output_format":42})"},
           {LLMProtocol::GeminiGenerateContent, R"({"generationConfig":{"responseMimeType":42}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":"IMAGE"}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[true]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[null]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[-1]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[1.5]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[2147483648]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[2147483648.0]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[9223372036854775808]}})"},
           {LLMProtocol::GeminiGenerateContent,
            R"({"generationConfig":{"responseModalities":[")" + oversized + R"("]}})"},
       }) {
    const RequestAttributes attrs = extract(protocol, payload);
    EXPECT_TRUE(attrs.output_type.empty()) << payload;
    EXPECT_TRUE(attrs.malformed) << payload;
  }
}

TEST(RequestInfoExtractorTest, OffloadedOutputTypeReadsAsAbsentAndFlags) {
  nlohmann::json json = parse(R"({"response_format":{}})");
  json["response_format"]["type"] =
      JsonWithExtBuf::makeExternalRef(JsonWithExtBuf::ExternalRef{10, 20});
  const RequestAttributes attrs =
      extractJson(LLMProtocol::OpenAiChatCompletions, json, "/v1/chat/completions");
  EXPECT_TRUE(attrs.output_type.empty());
  EXPECT_TRUE(attrs.malformed);
}

} // namespace
} // namespace RequestInfo
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
