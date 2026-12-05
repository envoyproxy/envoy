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
// It wraps a JsonWithExtBuf document as the request payload index.
// AiRequest is non-copyable and non-movable to ensure strict single-ownership semantics;
// ownership transfer across the filter pipeline is expressed via std::unique_ptr<AiRequest>.
class AiRequest {
public:
  // Reads the client's path for `protocol` and `body`. Whoever holds the path and the binding
  // supplies it, so the request needs neither.
  using BindingReader = std::function<std::optional<LlmBindingRead>(LLMProtocol protocol,
                                                                    const nlohmann::json& body)>;

  explicit AiRequest(JsonWithExtBuf request_index, LLMProtocol protocol = LLMProtocol::Unspecified,
                     BindingReader binding_reader = nullptr)
      : request_index_(std::move(request_index)), protocol_(protocol),
        binding_reader_(std::move(binding_reader)) {}
  ~AiRequest() = default;

  AiRequest(const AiRequest&) = delete;
  AiRequest& operator=(const AiRequest&) = delete;
  AiRequest(AiRequest&&) = delete;
  AiRequest& operator=(AiRequest&&) = delete;

  // The payload DOM -- the request's only mutable surface.
  const nlohmann::json& json() const { return request_index_.json(); }
  nlohmann::json& json() { return request_index_.json(); }

  // The whole index, external-buffer references included; only serialization needs it.
  const JsonWithExtBuf& request_index() const { return request_index_; }

  // Hands the index to the sink once the filters are done with the request.
  JsonWithExtBuf takeRequestIndex() { return std::move(request_index_); }

  // The payload's wire API, seeded with the declared one. A filter that identifies it sets it for
  // the filters after it.
  LLMProtocol protocol() const { return protocol_; }
  void setProtocol(LLMProtocol protocol) {
    if (protocol != protocol_) {
      // Each protocol has its own bindings, so the saved read no longer applies.
      binding_read_.reset();
    }
    protocol_ = protocol;
  }

  // The client's path as read under its binding; nullopt when none matches. Saved on the first
  // call so the filters share one path match; later edits to the request are not seen. Headers
  // are left out because filters edit them along the chain.
  const std::optional<LlmBindingRead>& bindingRead() const {
    if (!binding_read_.has_value()) {
      binding_read_.emplace(binding_reader_ != nullptr
                                ? binding_reader_(protocol_, request_index_.json())
                                : std::nullopt);
    }
    return *binding_read_;
  }

  // TODO(penguingao): Implement field streaming (AiRequest::stream, FieldStreamingSpec,
  // and FieldStreamingSession).

private:
  JsonWithExtBuf request_index_;
  LLMProtocol protocol_;
  const BindingReader binding_reader_;
  // Unset until the first read, and again after the protocol changes.
  mutable std::optional<std::optional<LlmBindingRead>> binding_read_;
};

using AiRequestPtr = std::unique_ptr<AiRequest>;

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
