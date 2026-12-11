#pragma once

#include <functional>
#include <optional>
#include <vector>

#include "source/extensions/filters/http/ai_protocol_manager/llm_binding.h"
#include "source/extensions/filters/http/ai_protocol_manager/token_usage.h"

#include "absl/strings/string_view.h"
#include "nlohmann/json_fwd.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

// The bindings Envoy knows an API by: shared by the transcoder's engine and the filters ahead of
// it, so every reader of a request path agrees on what it names.
struct ApiBindings {
  // The API's own HTTP layout (path and any default headers or body edits); null for APIs with
  // no built-in layout.
  LlmBindingConstSharedPtr api{};
  // Other layouts a client may arrive in, tried before `api`, such as Vertex AI's.
  std::vector<LlmBindingConstSharedPtr> client{};
};

// `protocol`'s bindings; both empty for an API Envoy knows no layout of.
const ApiBindings& apiBindings(LLMProtocol protocol);

// Matches `path` for a `protocol` request under `binding` (or the API's own bindings when null).
std::optional<LlmBindingMatch> matchClientPath(LLMProtocol protocol,
                                               const LlmBindingConstSharedPtr& binding,
                                               absl::string_view path);

// `matchClientPath` with `path` and `binding` held, so `AiRequest` caches one path match per
// protocol. `path` is copied so the matcher does not depend on the request headers staying alive.
std::function<std::optional<LlmBindingMatch>(LLMProtocol protocol)>
clientPathMatcher(absl::string_view path, LlmBindingConstSharedPtr binding);

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
