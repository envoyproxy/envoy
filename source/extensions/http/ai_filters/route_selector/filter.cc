#include "source/extensions/http/ai_filters/route_selector/filter.h"

#include "envoy/data/ai/v3/routing.pb.h"

#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RouteSelector {

namespace {

constexpr absl::string_view DefaultQuotaMetadataNamespace{"envoy.ai.route_quota"};
constexpr absl::string_view DefaultSelectedRouteMetadataNamespace{"envoy.ai.selected_route"};
constexpr absl::string_view QuotaSnapshotFilterStateKey{"envoy.ai.route_selector.quota_snapshot"};

// Per-filter-chain snapshot of eligible candidate indices computed on the first upstream attempt so
// mid-request mutations to RouteQuotaStatus cannot shift positional indexing across retries. Stored
// with FilterChain lifespan so internal redirects recompute from fresh downstream quota metadata.
class QuotaSnapshotObject : public StreamInfo::FilterState::Object {
public:
  QuotaSnapshotObject(std::vector<size_t> eligible_indices, bool skipped_any)
      : eligible_indices_(std::move(eligible_indices)), skipped_any_(skipped_any) {}

  const std::vector<size_t>& eligibleIndices() const { return eligible_indices_; }
  bool skippedAny() const { return skipped_any_; }

private:
  const std::vector<size_t> eligible_indices_;
  const bool skipped_any_;
};

const Http::LowerCaseString& googleApiKeyHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "x-goog-api-key");
}

const Http::LowerCaseString& apiKeyHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "x-api-key");
}

} // namespace

namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using HttpFilters::AiProtocolManager::LlmBindingObject;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::LlmProtocolFilterState;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;

absl::StatusOr<RouteSelectorFilterConfigSharedPtr> RouteSelectorFilterConfig::create(
    const envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector& proto,
    Stats::Scope& scope) {
  std::string quota_ns = proto.quota_metadata_namespace().empty()
                             ? std::string(DefaultQuotaMetadataNamespace)
                             : proto.quota_metadata_namespace();
  std::string selected_ns = proto.selected_route_metadata_namespace().empty()
                                ? std::string(DefaultSelectedRouteMetadataNamespace)
                                : proto.selected_route_metadata_namespace();
  if (quota_ns == selected_ns) {
    return absl::InvalidArgumentError(
        "quota_metadata_namespace and selected_route_metadata_namespace must be distinct");
  }
  return RouteSelectorFilterConfigSharedPtr(
      new RouteSelectorFilterConfig(std::move(quota_ns), std::move(selected_ns), scope));
}

RouteSelectorFilterConfig::RouteSelectorFilterConfig(std::string quota_metadata_namespace,
                                                     std::string selected_route_metadata_namespace,
                                                     Stats::Scope& scope)
    : stats_(RouteSelectorFilterStats{ALL_ROUTE_SELECTOR_FILTER_STATS(
          POOL_COUNTER_PREFIX(scope, "ai_protocol_manager.route_selector."))}),
      quota_metadata_namespace_(std::move(quota_metadata_namespace)),
      selected_route_metadata_namespace_(std::move(selected_route_metadata_namespace)) {}

RouteSelectorFilter::RouteSelectorFilter(
    RouteSelectorFilterConfigSharedPtr config,
    const HttpFilters::AiProtocolManager::AiFilterContext& context)
    : config_(std::move(config)), context_(context) {}

absl::Status
RouteSelectorFilter::decodeSync(HttpFilters::AiProtocolManager::AiRequest&,
                                HttpFilters::AiProtocolManager::LocalReplier reply_locally) {
  const StreamInfo::FilterStateSharedPtr& filter_state = context_.stream_info.filterState();

  auto reject = [&](Http::Code code, absl::string_view details, Stats::Counter& counter) {
    // Clear per-attempt outputs before replying so a local rejection never leaves stale state on
    // the shared downstream StreamInfo. FilterState has no erase method, so setData(key, nullptr)
    // leaves the key in place (hasDataWithName() stays true); current readers check presence via
    // getDataReadOnly() / getDataReadOnlyGeneric().
    filter_state->setData(FilterStateKeys::LlmProtocolResponse, nullptr,
                          StreamInfo::FilterState::LifeSpan::FilterChain);
    filter_state->setData(FilterStateKeys::ModelResolved, nullptr,
                          StreamInfo::FilterState::LifeSpan::FilterChain);
    filter_state->setData(FilterStateKeys::BindingResponse, nullptr,
                          StreamInfo::FilterState::LifeSpan::FilterChain);
    context_.stream_info.dynamicMetadata().mutable_typed_filter_metadata()->erase(
        config_->selectedRouteMetadataNamespace());
    counter.inc();
    std::move(reply_locally)(code, std::string(details));
    return absl::OkStatus();
  };

  auto routes =
      filter_state->getDataReadOnly<LlmRoutesFilterStateObject>(FilterStateKeys::ResolvedRoutes);

  if (!routes) {
    return reject(Http::Code::InternalServerError, "LLM routes not found",
                  config_->stats().invalid_route_data_);
  }

  if (routes->routes().empty()) {
    return reject(Http::Code::InternalServerError, "Invalid LLM request attempt",
                  config_->stats().invalid_route_data_);
  }

  std::optional<uint32_t> attempt = context_.stream_info.attemptCount();
  if (!attempt || *attempt == 0) {
    return reject(Http::Code::InternalServerError, "Invalid LLM request attempt",
                  config_->stats().invalid_route_data_);
  }

  // Snapshot eligible candidates on the first upstream attempt of this filter chain so
  // mid-request mutations to RouteQuotaStatus cannot shift positional indexing across retries.
  const auto* snapshot =
      filter_state->getDataReadOnly<QuotaSnapshotObject>(QuotaSnapshotFilterStateKey);
  if (snapshot == nullptr) {
    envoy::data::ai::v3::RouteQuotaStatus quota_status;
    absl::flat_hash_set<absl::string_view> over_quota_targets;
    const auto& typed_metadata = context_.stream_info.dynamicMetadata().typed_filter_metadata();
    if (const auto quota_it = typed_metadata.find(config_->quotaMetadataNamespace());
        quota_it != typed_metadata.end()) {
      const absl::Status unpack_status =
          TypeUtil::typeUrlToDescriptorFullName(quota_it->second.type_url()) ==
                  quota_status.GetTypeName()
              ? MessageUtil::unpackTo(quota_it->second, quota_status)
              : absl::InvalidArgumentError("Quota metadata is not a RouteQuotaStatus");
      if (unpack_status.ok()) {
        for (const std::string& target : quota_status.over_quota_targets()) {
          over_quota_targets.insert(target);
        }
      } else {
        config_->stats().invalid_quota_metadata_.inc();
        ENVOY_LOG(debug, "route_selector: failed to unpack RouteQuotaStatus from {}: {}",
                  config_->quotaMetadataNamespace(), unpack_status.message());
      }
    }

    std::vector<size_t> eligible_indices;
    eligible_indices.reserve(routes->routes().size());
    bool skipped_any = false;
    for (size_t i = 0; i < routes->routes().size(); ++i) {
      const LlmRoute& candidate = routes->routes()[i];
      if (!candidate.target_name.empty() && over_quota_targets.contains(candidate.target_name)) {
        skipped_any = true;
        continue;
      }
      eligible_indices.push_back(i);
    }

    auto created = std::make_shared<QuotaSnapshotObject>(std::move(eligible_indices), skipped_any);
    snapshot = created.get();
    filter_state->setData(QuotaSnapshotFilterStateKey, std::move(created),
                          StreamInfo::FilterState::LifeSpan::FilterChain);
  }

  const size_t target_eligible_index = *attempt - 1;
  if (target_eligible_index >= snapshot->eligibleIndices().size()) {
    if (snapshot->eligibleIndices().empty() && snapshot->skippedAny()) {
      return reject(Http::Code::TooManyRequests, "All candidate models are over quota",
                    config_->stats().over_quota_rejected_);
    } else if (snapshot->skippedAny()) {
      return reject(Http::Code::ServiceUnavailable, "All eligible models exhausted",
                    config_->stats().eligible_exhausted_);
    } else {
      return reject(Http::Code::InternalServerError, "Invalid LLM request attempt",
                    config_->stats().invalid_route_data_);
    }
  }

  const LlmRoute& route = routes->routes()[snapshot->eligibleIndices()[target_eligible_index]];
  if (route.llm_protocol == LLMProtocol::Unspecified) {
    return reject(Http::Code::InternalServerError, "Invalid LLM protocol",
                  config_->stats().invalid_route_data_);
  }

  // Cleanup headers we manage in this filter.
  context_.request_headers.remove(Http::CustomHeaders::get().Authorization);
  context_.request_headers.remove(googleApiKeyHeader());
  context_.request_headers.remove(apiKeyHeader());

  if (!route.api_key.empty()) {
    switch (route.llm_protocol) {
    case LLMProtocol::GeminiGenerateContent:
    case LLMProtocol::GeminiInteractions:
      context_.request_headers.setReferenceKey(googleApiKeyHeader(), route.api_key);
      break;
    default:
      context_.request_headers.setReferenceKey(Http::CustomHeaders::get().Authorization,
                                               route.api_key);
      break;
    }
  }

  Envoy::Http::Utility::updateAuthority(context_.request_headers, route.host_and_port, false,
                                        false);

  filter_state->setData(FilterStateKeys::LlmProtocolResponse,
                        std::make_shared<LlmProtocolFilterState>(route.llm_protocol),
                        StreamInfo::FilterState::LifeSpan::FilterChain);

  filter_state->setData(FilterStateKeys::ModelResolved,
                        std::make_shared<Router::StringAccessorImpl>(route.model),
                        StreamInfo::FilterState::LifeSpan::FilterChain);

  // Overwrite with nullptr when absent (leaves the key present; see reject above) so a retry
  // without a binding clears an earlier attempt's binding.
  filter_state->setData(FilterStateKeys::BindingResponse,
                        route.binding != nullptr ? std::make_shared<LlmBindingObject>(route.binding)
                                                 : nullptr,
                        StreamInfo::FilterState::LifeSpan::FilterChain);

  envoy::data::ai::v3::SelectedRoute selected_route;
  selected_route.set_target_name(route.target_name);
  selected_route.set_model(route.model);
  Protobuf::Any selected_any;
  MessageUtil::packFrom(selected_any, selected_route);
  (*context_.stream_info.dynamicMetadata()
        .mutable_typed_filter_metadata())[config_->selectedRouteMetadataNamespace()] =
      std::move(selected_any);

  config_->stats().success_.inc();

  return absl::OkStatus();
}

} // namespace RouteSelector
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
