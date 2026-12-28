#pragma once

#include <cstdint>

#include "source/extensions/filters/common/ratelimit/ratelimit.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace RateLimitFilter {
class XRateLimitHeaderUtils {
public:
  static void populateHeaders(const std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                              bool enabled,
                              const Filters::Common::RateLimit::DescriptorStatusList& statuses,
                              Http::ResponseHeaderMap& headers);

  static uint64_t
  convertRateLimitUnit(envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::Unit unit);
};

void populateRetryAfterHeader(const Filters::Common::RateLimit::DescriptorStatusList& statuses,
                              Http::ResponseHeaderMap& headers, bool enabled);

void removeRateLimitHeaders(Http::ResponseHeaderMap& headers);

} // namespace RateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
