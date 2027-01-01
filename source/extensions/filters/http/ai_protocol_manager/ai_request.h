#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_binding.h"
#include "source/extensions/filters/http/ai_protocol_manager/token_usage.h"

#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

// AiRequest represents the structured request payload presented to an AiFilter.
// It wraps a JsonWithExtBuf holding the request DOM and any backing PayloadReader.
// AiRequest is non-copyable and non-movable to ensure strict single-ownership semantics;
// ownership transfer across the filter pipeline is expressed via std::unique_ptr<AiRequest>.
class AiRequest {
public:
  // Matches the client path for `protocol`. Supplied by the caller that holds the path and binding.
  using BindingMatcher = std::function<std::optional<LlmBindingMatch>(LLMProtocol protocol)>;

  explicit AiRequest(JsonWithExtBuf request, LLMProtocol protocol = LLMProtocol::Unspecified,
                     BindingMatcher binding_matcher = nullptr)
      : request_(std::move(request)), protocol_(protocol),
        binding_matcher_(std::move(binding_matcher)) {}
  ~AiRequest() = default;

  AiRequest(const AiRequest&) = delete;
  AiRequest& operator=(const AiRequest&) = delete;
  AiRequest(AiRequest&&) = delete;
  AiRequest& operator=(AiRequest&&) = delete;

  // The payload DOM: the request's only mutable surface.
  const nlohmann::json& json() const { return request_.json(); }
  nlohmann::json& json() { return request_.json(); }

  // The request document, including external buffer references and its backing PayloadReader.
  const JsonWithExtBuf& request() const { return request_; }

  // Hands the request document to the sink once the filters are done with the request.
  JsonWithExtBuf takeRequest() { return std::move(request_); }

  // The payload's wire API, seeded with the declared one. A filter that identifies it sets it for
  // the filters after it.
  LLMProtocol protocol() const { return protocol_; }
  void setProtocol(LLMProtocol protocol) {
    if (protocol != protocol_) {
      // Each protocol has its own bindings, so the cached path match no longer applies.
      binding_match_.reset();
    }
    protocol_ = protocol;
  }

  // The cached path match under the request binding; nullopt when none matches. Computed once per
  // protocol so filters share a single URI match.
  const std::optional<LlmBindingMatch>& bindingMatch() const {
    if (!binding_match_.has_value()) {
      binding_match_.emplace(binding_matcher_ != nullptr ? binding_matcher_(protocol_)
                                                         : std::nullopt);
    }
    return *binding_match_;
  }

  // Evaluates the cached path match against the current body, so later filters see earlier body
  // edits without re-running URI matching. Headers are left out because filters edit them.
  std::optional<LlmBindingRead> bindingRead() const {
    const std::optional<LlmBindingMatch>& match = bindingMatch();
    if (!match.has_value()) {
      return std::nullopt;
    }
    return readMatchedBinding(*match, request_.json());
  }

  // TODO(penguingao): Implement field streaming (AiRequest::stream, FieldStreamingSpec,
  // and FieldStreamingSession).

private:
  JsonWithExtBuf request_;
  LLMProtocol protocol_;
  const BindingMatcher binding_matcher_;
  // Unset until the first match, and again after the protocol changes.
  mutable std::optional<std::optional<LlmBindingMatch>> binding_match_;
};

using AiRequestPtr = std::unique_ptr<AiRequest>;

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
