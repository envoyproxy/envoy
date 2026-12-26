#include "source/common/stream_info/stream_id_provider_impl.h"

#include <charconv>

namespace Envoy {
namespace StreamInfo {

std::optional<uint64_t> parseUuidPrefix(absl::string_view id) {
  constexpr size_t PrefixLength = 8;
  if (id.size() < PrefixLength) {
    return std::nullopt;
  }

  const char* end = id.data() + PrefixLength;
  uint32_t value;
  const auto [ptr, ec] = std::from_chars(id.data(), end, value, 16);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }

  return value;
}

} // namespace StreamInfo
} // namespace Envoy
