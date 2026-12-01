#pragma once

#include "envoy/stream_info/filter_state.h"

namespace Envoy {
namespace StreamInfo {

/**
 * Tunnel state shared by the two sides of one internal connection. The internal client connection
 * factory creates one object per connection and installs it in both the client and the server
 * connection filter state, with connection lifetime and no upstream sharing. It must never be
 * inherited from the initiating request: separate pooled connections need separate objects.
 *
 * The server side sets the response that established the tunnel. Requests using the client side
 * read it through their upstream filter state. Field access and serialization are forwarded to
 * the response and are empty until it is set. Both sides of an internal connection run on the
 * same dispatcher thread, so no locking is needed.
 */
class InternalConnectionTunnelState : public FilterState::Object {
public:
  static constexpr absl::string_view key() { return "envoy.internal_listener.tunnel_state"; }

  void setResponseHeaders(std::shared_ptr<const FilterState::Object> response_headers) {
    response_headers_ = std::move(response_headers);
  }
  const std::shared_ptr<const FilterState::Object>& responseHeaders() const {
    return response_headers_;
  }

  // FilterState::Object
  ProtobufTypes::MessagePtr serializeAsProto() const override {
    return response_headers_ != nullptr ? response_headers_->serializeAsProto() : nullptr;
  }
  std::optional<std::string> serializeAsString() const override {
    return response_headers_ != nullptr ? response_headers_->serializeAsString() : std::nullopt;
  }
  bool hasFieldSupport() const override { return true; }
  FieldType getField(absl::string_view name) const override {
    if (response_headers_ == nullptr) {
      return absl::monostate{};
    }
    return response_headers_->getField(name);
  }

private:
  std::shared_ptr<const FilterState::Object> response_headers_;
};

} // namespace StreamInfo
} // namespace Envoy
