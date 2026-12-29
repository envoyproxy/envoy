#include "source/extensions/rate_limit_response_consumers/ai_routes/config.h"

#include <optional>
#include <string>

#include "envoy/data/ai/v3/routing.pb.h"
#include "envoy/extensions/rate_limit_response_consumers/ai_routes/v3/ai_routes.pb.h"
#include "envoy/extensions/rate_limit_response_consumers/ai_routes/v3/ai_routes.pb.validate.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/numbers.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace RateLimitResponseConsumers {
namespace AiRoutes {

namespace {

constexpr absl::string_view DefaultTargetKey{"ai_target"};
constexpr absl::string_view DefaultMetadataNamespace{"envoy.ai.route_quota"};

namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;

/**
 * Response consumer that maps per-descriptor rate limit statuses onto candidate AI routes,
 * publishing RouteQuotaStatus typed dynamic metadata for over-quota targets when at least one
 * candidate remains eligible.
 */
class AiRoutesConsumer : public RateLimit::ResponseConsumer {
public:
  explicit AiRoutesConsumer(
      const envoy::extensions::rate_limit_response_consumers::ai_routes::v3::AiRoutesConsumer&
          config)
      : target_key_(config.target_key().empty() ? std::string(DefaultTargetKey)
                                                : config.target_key()),
        metadata_namespace_(config.metadata_namespace().empty()
                                ? std::string(DefaultMetadataNamespace)
                                : config.metadata_namespace()),
        update_max_retries_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, update_max_retries, true)) {}

  // RateLimit::ResponseConsumer
  RateLimit::ResponseConsumerResult consume(RateLimit::OverallStatus overall_status,
                                            absl::Span<const RateLimit::Descriptor> descriptors,
                                            absl::Span<const RateLimit::DescriptorStatus> statuses,
                                            Http::RequestHeaderMap& request_headers,
                                            StreamInfo::StreamInfo& stream_info) const override {
    if (overall_status != RateLimit::OverallStatus::OverLimit || descriptors.empty() ||
        statuses.size() != descriptors.size()) {
      return {RateLimit::ResponseDecision::Default, false};
    }

    const auto* routes = stream_info.filterState()->getDataReadOnly<LlmRoutesFilterStateObject>(
        FilterStateKeys::ResolvedRoutes);
    if (routes == nullptr || routes->routes().empty()) {
      return {RateLimit::ResponseDecision::Default, false};
    }

    absl::flat_hash_set<absl::string_view> candidate_targets;
    candidate_targets.reserve(routes->routes().size());
    for (const LlmRoute& route : routes->routes()) {
      if (!route.target_name.empty()) {
        candidate_targets.insert(route.target_name);
      }
    }
    if (candidate_targets.empty()) {
      return {RateLimit::ResponseDecision::Default, false};
    }

    absl::flat_hash_set<absl::string_view> over_quota_targets;
    bool saw_candidate_descriptor = false;
    bool saw_candidate_over_limit = false;
    for (size_t i = 0; i < descriptors.size(); ++i) {
      std::optional<absl::string_view> target_name;
      size_t target_key_count = 0;
      for (const RateLimit::DescriptorEntry& entry : descriptors[i].entries_) {
        if (entry.key_ == target_key_) {
          target_name = entry.value_;
          ++target_key_count;
        }
      }

      // Treat descriptors with duplicate target_key entries as non-candidate (ambiguous).
      const bool is_candidate = target_key_count == 1 && target_name.has_value() &&
                                candidate_targets.contains(*target_name);
      if (is_candidate) {
        saw_candidate_descriptor = true;
      }

      if (statuses[i].code == RateLimit::DescriptorStatus::Code::OverLimit) {
        if (!is_candidate) {
          // A non-candidate (global or unrelated) rate limit was exceeded.
          return {RateLimit::ResponseDecision::Reject, false};
        }
        over_quota_targets.insert(*target_name);
        saw_candidate_over_limit = true;
      }
    }

    if (!saw_candidate_descriptor || !saw_candidate_over_limit) {
      // No candidate descriptor was marked over limit; preserve the filter's default decision
      // (for example, when overall_status was OverLimit due to a non-descriptor limit).
      return {RateLimit::ResponseDecision::Default, false};
    }

    // Merge with any existing RouteQuotaStatus written earlier on this stream (for example, by an
    // earlier rate limit filter or ext_proc) so stacked consumers cannot discard earlier
    // exclusions.
    envoy::data::ai::v3::RouteQuotaStatus existing_quota;
    const auto& typed_metadata = stream_info.dynamicMetadata().typed_filter_metadata();
    if (const auto existing_it = typed_metadata.find(metadata_namespace_);
        existing_it != typed_metadata.end() &&
        TypeUtil::typeUrlToDescriptorFullName(existing_it->second.type_url()) ==
            existing_quota.GetTypeName()) {
      if (MessageUtil::unpackTo(existing_it->second, existing_quota).ok()) {
        for (const std::string& target : existing_quota.over_quota_targets()) {
          over_quota_targets.insert(target);
        }
      } else {
        // Clear any fields partially populated before wire parsing failed.
        existing_quota.Clear();
      }
    }

    size_t eligible_count = 0;
    for (const LlmRoute& route : routes->routes()) {
      if (route.target_name.empty() || !over_quota_targets.contains(route.target_name)) {
        ++eligible_count;
      }
    }

    if (eligible_count == 0) {
      return {RateLimit::ResponseDecision::Reject, false};
    }

    envoy::data::ai::v3::RouteQuotaStatus quota_status;
    absl::flat_hash_set<absl::string_view> emitted;
    emitted.reserve(over_quota_targets.size());
    for (const LlmRoute& route : routes->routes()) {
      if (!route.target_name.empty() && over_quota_targets.contains(route.target_name) &&
          emitted.insert(route.target_name).second) {
        quota_status.add_over_quota_targets(route.target_name);
      }
    }
    for (const std::string& target : existing_quota.over_quota_targets()) {
      if (!target.empty() && emitted.insert(target).second) {
        quota_status.add_over_quota_targets(target);
      }
    }

    Protobuf::Any quota_any;
    MessageUtil::packFrom(quota_any, quota_status);
    (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())[metadata_namespace_] =
        std::move(quota_any);

    if (update_max_retries_) {
      const uint64_t desired_retries = eligible_count - 1;
      uint64_t current_retries = 0;
      if (request_headers.EnvoyMaxRetries() == nullptr ||
          !absl::SimpleAtoi(request_headers.getEnvoyMaxRetriesValue(), &current_retries) ||
          current_retries > desired_retries) {
        request_headers.setEnvoyMaxRetries(desired_retries);
      }
    }

    return {RateLimit::ResponseDecision::Allow, false};
  }

private:
  const std::string target_key_;
  const std::string metadata_namespace_;
  const bool update_max_retries_;
};

} // namespace

std::string AiRoutesConsumerFactory::name() const {
  return "envoy.rate_limit_response_consumers.ai_routes";
}

ProtobufTypes::MessagePtr AiRoutesConsumerFactory::createEmptyConfigProto() {
  return std::make_unique<
      envoy::extensions::rate_limit_response_consumers::ai_routes::v3::AiRoutesConsumer>();
}

absl::StatusOr<RateLimit::ResponseConsumerPtr>
AiRoutesConsumerFactory::createResponseConsumerFromProto(
    const Protobuf::Message& message, Server::Configuration::CommonFactoryContext& context) {
  const auto& config = MessageUtil::downcastAndValidate<
      const envoy::extensions::rate_limit_response_consumers::ai_routes::v3::AiRoutesConsumer&>(
      message, context.messageValidationVisitor());
  return std::make_unique<AiRoutesConsumer>(config);
}

REGISTER_FACTORY(AiRoutesConsumerFactory, RateLimit::ResponseConsumerFactory);

} // namespace AiRoutes
} // namespace RateLimitResponseConsumers
} // namespace Extensions
} // namespace Envoy
