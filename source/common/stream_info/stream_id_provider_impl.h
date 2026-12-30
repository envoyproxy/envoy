#pragma once

#include <cstdint>
#include <string>

#include "envoy/stream_info/stream_id_provider.h"

namespace Envoy {
namespace StreamInfo {

// Parse the first eight hexadecimal digits used for stable sampling. Ignore the rest of the ID.
std::optional<uint64_t> parseUuidPrefix(absl::string_view id);

// Simple implementation of StreamIdProvider that returns the unique
// stream ID.
class StreamIdProviderImpl : public StreamIdProvider {
public:
  StreamIdProviderImpl(std::string&& id) : id_(std::move(id)) {}

  // StreamInfo::StreamIdProvider
  std::optional<absl::string_view> toStringView() const override {
    return std::make_optional<absl::string_view>(id_);
  }

  // This is only supported for UUID format ids.
  std::optional<uint64_t> toInteger() const override { return parseUuidPrefix(id_); }

private:
  const std::string id_;
};

} // namespace StreamInfo
} // namespace Envoy
