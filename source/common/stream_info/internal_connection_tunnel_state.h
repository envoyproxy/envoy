#pragma once

#include "envoy/http/header_map.h"
#include "envoy/stream_info/filter_state.h"

namespace Envoy {
namespace StreamInfo {

/**
 * Tunnel state shared by the two sides of one internal connection. The internal client connection
 * factory creates one object per connection and installs it in both connection filter states, with
 * connection lifetime and no upstream sharing. It must never be inherited from the initiating
 * request: separate pooled connections need separate objects.
 *
 * Requests using the client side read it under key(). The server side holds it under serverKey(),
 * which only the TCP proxy reads, so access logs on the internal listener don't find an empty
 * object before the upstream one. The TCP proxy sets the response that established the tunnel.
 * Both sides of an internal connection run on the same dispatcher thread, so no locking is needed.
 */
class InternalConnectionTunnelState : public FilterState::Object {
public:
  static constexpr absl::string_view key() { return "envoy.internal_listener.tunnel_state"; }
  static constexpr absl::string_view serverKey() {
    return "envoy.internal_listener.server_tunnel_state";
  }

  void setResponseHeaders(std::shared_ptr<const Http::TunnelResponseHeadersOrTrailers> headers) {
    response_headers_ = std::move(headers);
  }

  // FilterState::Object
  ProtobufTypes::MessagePtr serializeAsProto() const override {
    return response_headers_ != nullptr ? response_headers_->serializeAsProto() : nullptr;
  }
  std::optional<std::string> serializeAsString() const override {
    return response_headers_ != nullptr ? response_headers_->serializeAsString() : std::nullopt;
  }
  bool hasFieldSupport() const override { return true; }
  // Returns the value of a header that appears exactly once. Names are case-insensitive.
  FieldType getField(absl::string_view name) const override {
    if (response_headers_ == nullptr || !Http::validHeaderString(name)) {
      return absl::monostate{};
    }
    const auto values = response_headers_->value().get(Http::LowerCaseString(name));
    if (values.size() != 1) {
      return absl::monostate{};
    }
    return values[0]->value().getStringView();
  }

private:
  std::shared_ptr<const Http::TunnelResponseHeadersOrTrailers> response_headers_;
};

} // namespace StreamInfo
} // namespace Envoy
