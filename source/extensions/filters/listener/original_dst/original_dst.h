#pragma once

#include "envoy/common/hashable.h"
#include "envoy/network/filter.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/common/logger.h"
#include "source/common/network/utility.h"
#include "source/common/singleton/const_singleton.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace OriginalDst {

class FilterNameValues {
public:
  const std::string Name = "envoy.filters.listener.original_dst";
  const std::string LocalField = "local";
  const std::string LocalFilterStateKey = "envoy.filters.listener.original_dst.local_ip";
  const std::string RemoteFilterStateKey = "envoy.filters.listener.original_dst.remote_ip";
  const std::string LocalPortFilterStateKey = "envoy.filters.listener.original_dst.local_port";
};

using FilterNames = ConstSingleton<FilterNameValues>;

/**
 * All stats for the original destination filter. @see stats_macros.h
 */
#define ALL_ORIGINAL_DST_STATS(COUNTER)                                                            \
  COUNTER(lookup_success)                                                                          \
  COUNTER(lookup_transparent_fallback)                                                             \
  COUNTER(lookup_not_found)                                                                        \
  COUNTER(lookup_not_supported)                                                                    \
  COUNTER(lookup_error)

/**
 * Definition of all stats for the original destination filter. @see stats_macros.h
 */
struct OriginalDstStats {
  ALL_ORIGINAL_DST_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Configuration shared by the original destination filters of a listener.
 */
class FilterConfig {
public:
  explicit FilterConfig(Stats::Scope& scope);

  const OriginalDstStats& stats() const { return stats_; }

private:
  OriginalDstStats stats_;
};

using FilterConfigSharedPtr = std::shared_ptr<FilterConfig>;

/**
 * Implementation of an original destination listener filter.
 */
class OriginalDstFilter : public Network::ListenerFilter, Logger::Loggable<Logger::Id::filter> {
public:
  OriginalDstFilter(const FilterConfigSharedPtr& config,
                    const envoy::config::core::v3::TrafficDirection& traffic_direction)
      : config_(config), traffic_direction_(traffic_direction) {
    // [[maybe_unused]] attribute is not supported on GCC for class members. We trivially use the
    // parameter here to silence the warning.
    (void)traffic_direction_;
  }

  virtual Network::Utility::OriginalDstLookup lookupOriginalDst(Network::Socket& sock);

  // Network::ListenerFilter
  Network::FilterStatus onAccept(Network::ListenerFilterCallbacks& cb) override;

  size_t maxReadBytes() const override { return 0; }

  Network::FilterStatus onData(Network::ListenerFilterBuffer&) override {
    return Network::FilterStatus::Continue;
  };

private:
  // Counts how the lookup found the original destination of an IP socket.
  void recordLookup(const Network::Utility::OriginalDstLookup& lookup);

  const FilterConfigSharedPtr config_;
  envoy::config::core::v3::TrafficDirection traffic_direction_;
};

} // namespace OriginalDst
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
