#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "envoy/network/address.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Network {

struct ProxyProtocolTLV {
  const uint8_t type;
  const std::vector<unsigned char> value;
};

using ProxyProtocolTLVVector = std::vector<ProxyProtocolTLV>;

struct ProxyProtocolData {
  const Network::Address::InstanceConstSharedPtr src_addr_;
  const Network::Address::InstanceConstSharedPtr dst_addr_;
  const ProxyProtocolTLVVector tlv_vector_;
  // The source is prefixed with its length so that two different address pairs never give the
  // same string. Joined as they are, 1.2.3.4:5 -> 67.8.9.1:80 and 1.2.3.4:56 -> 7.8.9.1:80 would
  // both be "1.2.3.4:567.8.9.1:80". A separator would not do, as a pipe path can contain any
  // character.
  std::string asStringForHash() const {
    const absl::string_view src = src_addr_ ? src_addr_->asStringView() : "null";
    return absl::StrCat(src.size(), ":", src, dst_addr_ ? dst_addr_->asStringView() : "null");
  }
};

enum class ProxyProtocolVersion { NotFound = 1, V1 = 2, V2 = 3 };

struct ProxyProtocolDataWithVersion : public ProxyProtocolData {
  const std::optional<ProxyProtocolVersion> version_;
};
} // namespace Network
} // namespace Envoy
