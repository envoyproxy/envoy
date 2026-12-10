#include "source/extensions/http/ai_filters/request_info/config.h"

#include "envoy/registry/registry.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/http/ai_filters/request_info/filter.h"

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RequestInfo {

absl::StatusOr<HttpFilters::AiProtocolManager::AiFilterFactoryCb>
RequestInfoFilterConfigFactory::createAiFilterFactory(
    const Protobuf::Message& config, Server::Configuration::ServerFactoryContext& context,
    Stats::Scope& scope) {
  const auto& proto = MessageUtil::downcastAndValidate<
      const envoy::extensions::http::ai_filters::request_info::v3::RequestInfo&>(
      config, context.messageValidationVisitor());
  auto filter_config = std::make_shared<const RequestInfoFilterConfig>(proto, scope);
  if (filter_config->extraction().has_value()) {
    const ExtractionConfig& extraction = *filter_config->extraction();
    const ExtractionLimits& limits = extraction.limits;
    // The total bounds every value too, so a larger per-value cap would silently never apply.
    if (limits.max_value_bytes > limits.max_total_bytes) {
      return absl::InvalidArgumentError(
          absl::StrCat("request_info: extraction.limits.max_value_bytes (", limits.max_value_bytes,
                       ") must not exceed max_total_bytes (", limits.max_total_bytes, ")"));
    }
    // Defaults are operator set and not charged per request, so hold them to the same cap here.
    for (const ExtractionRule& rule : extraction.rules) {
      if (rule.on_missing.has_value() && rule.on_missing->ByteSizeLong() > limits.max_value_bytes) {
        return absl::InvalidArgumentError(
            absl::StrCat("request_info: extraction rule '", rule.key, "' on_missing (",
                         rule.on_missing->ByteSizeLong(), " bytes) exceeds max_value_bytes (",
                         limits.max_value_bytes, ")"));
      }
    }
  }
  return [filter_config](const HttpFilters::AiProtocolManager::AiFilterContext& stream_context)
             -> HttpFilters::AiProtocolManager::AiFilterSharedPtr {
    return std::make_shared<RequestInfoFilter>(filter_config, stream_context);
  };
}

REGISTER_FACTORY(RequestInfoFilterConfigFactory,
                 HttpFilters::AiProtocolManager::AiFilterConfigFactory);

} // namespace RequestInfo
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
