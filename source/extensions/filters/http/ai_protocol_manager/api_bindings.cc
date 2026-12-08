#include "source/extensions/filters/http/ai_protocol_manager/api_bindings.h"

#include <memory>
#include <string>
#include <utility>

#include "source/common/common/macros.h"
#include "source/extensions/filters/http/ai_protocol_manager/uri_pattern.h"

#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

namespace {

// A binding Envoy defines. Its pattern is a constant, so it parses.
LlmBindingConstSharedPtr builtInBinding(absl::string_view pattern,
                                        std::vector<LlmBinding::Mutation>&& mutations) {
  return std::make_shared<const LlmBinding>(*UriPattern::parse(pattern), std::move(mutations));
}

// Gemini names the model and the streaming mode in the path alone.
std::vector<LlmBinding::Mutation> geminiMutations() {
  return {{.body_field = "model"}, {.body_field = "stream"}};
}

ApiBindings anthropicBindings() {
  return ApiBindings{
      // The Anthropic API's layout: a fixed path, with the API version in a header rather than in
      // the body or the path. A request leaves in it unless a binding names another.
      .api = builtInBinding("/v1/messages", {{.header = "anthropic-version",
                                              .value = nlohmann::json("2023-06-01"),
                                              .keep_existing = true}}),
      // Claude on Vertex AI: the model in the path alone, and the Vertex API version in the body
      // rather than in the API's header, which is removed so it does not leak to Vertex.
      .client = {builtInBinding(
          "/{version}/projects/{project}/locations/{location}/publishers/anthropic/models/"
          "{model}:{rawPredict|streamRawPredict}",
          {{.body_field = "model"},
           {.body_field = "anthropic_version",
            .value = nlohmann::json("vertex-2023-10-16"),
            .keep_existing = true},
           {.header = "anthropic-version"}})},
  };
}

ApiBindings geminiBindings() {
  return ApiBindings{
      // The Gemini API's layout, which a request leaves in unless a binding names another, such
      // as Vertex AI's, which nests the same methods under a project and a location.
      .api =
          builtInBinding("/v1beta/models/{model}:{generateContent|streamGenerateContent?alt=sse}",
                         geminiMutations()),
      // The Gemini API under any version. A client binding so the version is read from the path
      // and a request that leaves in the same layout keeps it.
      .client = {builtInBinding(
                     "/{version}/models/{model}:{generateContent|streamGenerateContent?alt=sse}",
                     geminiMutations()),
                 builtInBinding(
                     "/{version}/projects/{project}/locations/{location}/publishers/google/models/"
                     "{model}:{generateContent|streamGenerateContent?alt=sse}",
                     geminiMutations()),
                 // Vertex AI express mode: the same methods with no project or location.
                 builtInBinding("/{version}/publishers/google/models/"
                                "{model}:{generateContent|streamGenerateContent?alt=sse}",
                                geminiMutations())},
  };
}

ApiBindings openAiChatBindings() {
  return ApiBindings{
      // OpenAI Chat Completions carries everything in the body on a fixed path.
      .api = builtInBinding("/v1/chat/completions", {}),
  };
}

} // namespace

const ApiBindings& apiBindings(LLMProtocol protocol) {
  switch (protocol) {
  case LLMProtocol::OpenAiChatCompletions: {
    CONSTRUCT_ON_FIRST_USE(ApiBindings, openAiChatBindings());
  }
  case LLMProtocol::AnthropicMessages: {
    CONSTRUCT_ON_FIRST_USE(ApiBindings, anthropicBindings());
  }
  case LLMProtocol::GeminiGenerateContent: {
    CONSTRUCT_ON_FIRST_USE(ApiBindings, geminiBindings());
  }
  case LLMProtocol::OpenAiResponses:
  case LLMProtocol::GeminiInteractions:
  case LLMProtocol::Unspecified:
    break;
  }
  CONSTRUCT_ON_FIRST_USE(ApiBindings);
}

std::optional<LlmBindingMatch> matchClientPath(LLMProtocol protocol,
                                               const LlmBindingConstSharedPtr& binding,
                                               absl::string_view path) {
  const ApiBindings& api = apiBindings(protocol);
  return matchClientPath(binding, api.api, api.client, path);
}

std::function<std::optional<LlmBindingMatch>(LLMProtocol protocol)>
clientPathMatcher(absl::string_view path, LlmBindingConstSharedPtr binding) {
  return [path = std::string(path), binding = std::move(binding)](LLMProtocol protocol) {
    return matchClientPath(protocol, binding, path);
  };
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
