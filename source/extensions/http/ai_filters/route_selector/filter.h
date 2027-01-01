#pragma once

#include "envoy/extensions/http/ai_filters/route_selector/v3/route_selector.pb.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/common/logger.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/http/ai_filters/common/sync_filter.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RouteSelector {

// `success`: a route was selected for the current attempt and applied to headers and filter state.
// `invalid_route_data`: the resolved routes filter state is missing, the upstream attempt count is
// missing or out of bounds (without quota skipping), or the selected route has an unspecified LLM
// protocol.
// `over_quota_rejected`: all candidate routes were marked over quota and the request was rejected
// locally with 429.
// `eligible_exhausted`: retries exceeded the remaining eligible routes after quota filtering and
// the attempt failed locally with 503.
// `invalid_quota_metadata`: the configured quota metadata namespace held an entry that could not
// be unpacked as `RouteQuotaStatus`; the filter failed open without skipping candidates.
#define ALL_ROUTE_SELECTOR_FILTER_STATS(COUNTER)                                                   \
  COUNTER(success)                                                                                 \
  COUNTER(invalid_route_data)                                                                      \
  COUNTER(over_quota_rejected)                                                                     \
  COUNTER(eligible_exhausted)                                                                      \
  COUNTER(invalid_quota_metadata)

struct RouteSelectorFilterStats {
  ALL_ROUTE_SELECTOR_FILTER_STATS(GENERATE_COUNTER_STRUCT)
};

// Shared configuration and statistics for the RouteSelector AI filter.
class RouteSelectorFilterConfig {
public:
  static absl::StatusOr<std::shared_ptr<const RouteSelectorFilterConfig>>
  create(const envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector& proto,
         Stats::Scope& scope);

  const RouteSelectorFilterStats& stats() const { return stats_; }
  const std::string& quotaMetadataNamespace() const { return quota_metadata_namespace_; }
  const std::string& selectedRouteMetadataNamespace() const {
    return selected_route_metadata_namespace_;
  }

private:
  RouteSelectorFilterConfig(std::string quota_metadata_namespace,
                            std::string selected_route_metadata_namespace, Stats::Scope& scope);

  const RouteSelectorFilterStats stats_;
  const std::string quota_metadata_namespace_;
  const std::string selected_route_metadata_namespace_;
};
using RouteSelectorFilterConfigSharedPtr = std::shared_ptr<const RouteSelectorFilterConfig>;

// Upstream AI filter that selects the resolved LLM route for the current upstream attempt.
//
// Reads the candidate `LlmRoute` list published in `envoy.ai.routes`
// (`FilterStateKeys::ResolvedRoutes`, typically by the downstream `model_router` filter) and
// indexes into it using the 1-based upstream `StreamInfo::attemptCount()` so each retry advances to
// the next fallback target.
//
// For the selected route, this filter:
// - Strips existing `authorization`, `x-goog-api-key`, and `x-api-key` request headers, and sets
//   the target route's credential (`x-goog-api-key` for `GEMINI_GENERATE_CONTENT` and
//   `GEMINI_INTERACTIONS`, `authorization` otherwise) when configured.
// - Updates `:authority` (`Host`) to the route's `host_and_port`.
// - Publishes per-attempt filter state (`FilterChain` lifespan) for downstream upstream AI filters
//   such as `transcoder`:
//   - `envoy.ai.llm_protocol.response` (`FilterStateKeys::LlmProtocolResponse`)
//   - `envoy.ai.model.resolved` (`FilterStateKeys::ModelResolved`)
//   - `envoy.ai.binding.response` (`FilterStateKeys::BindingResponse`)
class RouteSelectorFilter : public Common::SyncAiFilter,
                            public Logger::Loggable<Logger::Id::ai_protocol_manager> {
public:
  RouteSelectorFilter(RouteSelectorFilterConfigSharedPtr config,
                      const HttpFilters::AiProtocolManager::AiFilterContext& context);

  // Common::SyncAiFilter
  absl::Status decodeSync(HttpFilters::AiProtocolManager::AiRequest& request,
                          HttpFilters::AiProtocolManager::LocalReplier reply_locally) override;

private:
  RouteSelectorFilterConfigSharedPtr config_;
  HttpFilters::AiProtocolManager::AiFilterContext context_;
};

} // namespace RouteSelector
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
