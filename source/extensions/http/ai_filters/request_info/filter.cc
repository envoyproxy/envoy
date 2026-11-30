#include "source/extensions/http/ai_filters/request_info/filter.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

#include "envoy/data/ai/v3/request_info.pb.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_request.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_protocol_conversion.h"
#include "source/extensions/http/ai_filters/request_info/extractor.h"

#include "absl/strings/string_view.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RequestInfo {

using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::AiRequest;
using HttpFilters::AiProtocolManager::LocalReplier;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;

namespace {

constexpr absl::string_view DefaultMetadataNamespace{"envoy.ai.request_info"};

envoy::data::ai::v3::RequestInfo toProto(const RequestAttributes& attrs) {
  envoy::data::ai::v3::RequestInfo typed;
  typed.set_input_llm_protocol(HttpFilters::AiProtocolManager::protocolToProto(attrs.llm_protocol));
  typed.set_model(attrs.model);
  if (attrs.stream.has_value()) {
    typed.mutable_stream()->set_value(attrs.stream.value());
  }
  if (attrs.max_output_tokens.has_value()) {
    typed.mutable_max_output_tokens()->set_value(attrs.max_output_tokens.value());
  }
  if (attrs.message_count.has_value()) {
    typed.mutable_message_count()->set_value(attrs.message_count.value());
  }
  if (attrs.tool_count.has_value()) {
    typed.mutable_tool_count()->set_value(attrs.tool_count.value());
  }
  return typed;
}

// The payload is bounded by the manager's buffer limits and the ratio by 1.0, so the product
// stays well inside the exactly-representable range.
uint64_t estimateInputTokens(uint64_t payload_bytes, double tokens_per_byte) {
  return static_cast<uint64_t>(std::ceil(static_cast<double>(payload_bytes) * tokens_per_byte));
}

} // namespace

RequestInfoFilterConfig::RequestInfoFilterConfig(
    const envoy::extensions::http::ai_filters::request_info::v3::RequestInfo& proto,
    Stats::Scope& scope)
    : stats_(RequestInfoFilterStats{ALL_REQUEST_INFO_FILTER_STATS(
          POOL_COUNTER_PREFIX(scope, "ai_protocol_manager.request_info."))}),
      metadata_namespace_(proto.metadata_namespace().empty() ? std::string(DefaultMetadataNamespace)
                                                             : proto.metadata_namespace()),
      tokens_per_byte_(proto.has_token_estimation()
                           ? std::make_optional(proto.token_estimation().tokens_per_byte())
                           : std::nullopt) {}

RequestInfoFilter::RequestInfoFilter(RequestInfoFilterConfigSharedPtr config,
                                     const AiFilterContext& context)
    : config_(std::move(config)), context_(context) {}

absl::Status RequestInfoFilter::decodeSync(AiRequest& request, LocalReplier) {
  publish(request);
  return absl::OkStatus();
}

void RequestInfoFilter::publish(const AiRequest& request) {
  StreamInfo::StreamInfo& stream_info = context_.stream_info;
  if (stream_info.dynamicMetadata().typed_filter_metadata().contains(
          config_->metadataNamespace())) {
    ENVOY_LOG(debug, "request_info: namespace {} already published; skipping",
              config_->metadataNamespace());
    config_->stats().duplicate_.inc();
    return;
  }

  const RequestAttributes attrs = extractRequestAttributes(request.protocol(), request.json(),
                                                           context_.request_headers.getPathValue());
  envoy::data::ai::v3::RequestInfo record = toProto(attrs);
  std::optional<uint64_t> estimated_input_tokens;
  if (config_->tokensPerByte().has_value()) {
    estimated_input_tokens =
        estimateInputTokens(context_.request_payload_bytes, *config_->tokensPerByte());
    record.mutable_estimated_input_tokens()->set_value(*estimated_input_tokens);
  }
  Protobuf::Any typed_any;
  MessageUtil::packFrom(typed_any, record);
  stream_info.setDynamicTypedMetadata(config_->metadataNamespace(), typed_any);
  storeModel(attrs.model);
  const StreamInfo::FilterStateSharedPtr& filter_state = stream_info.filterState();
  if (!filter_state->hasDataWithName(FilterStateKeys::RequestInfoState)) {
    HttpFilters::AiProtocolManager::AiRequestInfo fs_info;
    fs_info.input_llm_protocol = attrs.llm_protocol;
    fs_info.model = attrs.model;
    fs_info.max_output_tokens = attrs.max_output_tokens;
    fs_info.estimated_input_tokens = estimated_input_tokens;
    filter_state->setData(
        FilterStateKeys::RequestInfoState,
        std::make_shared<HttpFilters::AiProtocolManager::RequestInfoFilterStateObject>(
            std::move(fs_info)),
        StreamInfo::FilterState::LifeSpan::FilterChain);
  }

  config_->stats().published_.inc();
  if (attrs.malformed) {
    config_->stats().partial_.inc();
  }
  ENVOY_LOG(trace, "request_info: published to namespace {}", config_->metadataNamespace());
}

void RequestInfoFilter::storeModel(absl::string_view model) {
  const StreamInfo::FilterStateSharedPtr& filter_state = context_.stream_info.filterState();
  // A filter ahead may have set the object with another life span, which setData rejects.
  if (model.empty() || filter_state->hasDataWithName(FilterStateKeys::ModelRequest)) {
    return;
  }
  filter_state->setData(FilterStateKeys::ModelRequest,
                        std::make_shared<Router::StringAccessorImpl>(model),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
}

} // namespace RequestInfo
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
