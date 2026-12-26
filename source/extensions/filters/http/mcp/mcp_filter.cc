#include "source/extensions/filters/http/mcp/mcp_filter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/tracing/trace_driver.h"

#include "source/common/common/assert.h"
#include "source/common/common/base64.h"
#include "source/common/common/logger.h"
#include "source/common/common/macros.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/common/tracing/tracing_validation.h"
#include "source/extensions/filters/common/mcp/constants.h"
#include "source/extensions/filters/common/mcp/filter_state.h"
#include "source/extensions/filters/http/mcp/mcp_json_parser.h"

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {

using FilterStateObject = Filters::Common::Mcp::FilterStateObject;
using TraceContextPropagationConfig =
    ::envoy::extensions::filters::http::mcp::v3::Mcp::TraceContextPropagationConfig;

namespace {
const Http::LowerCaseString kMcpSessionId{
    Filters::Common::Mcp::McpConstants::MCP_SESSION_ID_HEADER};

const Http::LowerCaseString kMcpMethod{Filters::Common::Mcp::McpConstants::MCP_METHOD_HEADER};

const Http::LowerCaseString kMcpName{Filters::Common::Mcp::McpConstants::MCP_NAME_HEADER};

const Http::LowerCaseString kMcpProtocolVersion{
    Filters::Common::Mcp::McpConstants::MCP_PROTOCOL_VERSION_HEADER};

constexpr absl::string_view kBase64SentinelPrefix = "=?base64?";
constexpr absl::string_view kBase64SentinelSuffix = "?=";

constexpr std::array<absl::string_view, 5> kKnownProtocolVersions = {
    Filters::Common::Mcp::McpConstants::MCP_VERSION_2024_11_05,
    Filters::Common::Mcp::McpConstants::MCP_VERSION_2025_03_26,
    Filters::Common::Mcp::McpConstants::MCP_VERSION_2025_06_18,
    Filters::Common::Mcp::McpConstants::MCP_VERSION_2025_11_25,
    Filters::Common::Mcp::McpConstants::MCP_VERSION_2026_07_28,
};

std::optional<size_t> protocolVersionIndex(absl::string_view version) {
  for (size_t i = 0; i < kKnownProtocolVersions.size(); ++i) {
    if (kKnownProtocolVersions[i] == version) {
      return i;
    }
  }
  return std::nullopt;
}

std::optional<std::string> decodeMcpHeaderValue(absl::string_view value) {
  if (!absl::StartsWith(value, kBase64SentinelPrefix) ||
      !absl::EndsWith(value, kBase64SentinelSuffix)) {
    return std::string(value);
  }

  const absl::string_view encoded =
      value.substr(kBase64SentinelPrefix.size(),
                   value.size() - kBase64SentinelPrefix.size() - kBase64SentinelSuffix.size());

  std::string decoded = Base64::decode(encoded);

  // Base64::decode() returns an empty string for malformed non-empty input.
  if (!encoded.empty() && decoded.empty()) {
    return std::nullopt;
  }

  return decoded;
}

// Returns the value of a request header that must appear at most once: the value itself, an empty
// value if the header is absent, or std::nullopt if the header is repeated.
std::optional<absl::string_view> singleHeaderValue(const Http::RequestHeaderMap& headers,
                                                   const Http::LowerCaseString& name) {
  const auto values = headers.get(name);
  if (values.size() > 1) {
    return std::nullopt;
  }
  return values.empty() ? absl::string_view() : values[0]->value().getStringView();
}

void setNestedStringValue(Protobuf::Struct& metadata, absl::string_view path,
                          absl::string_view value) {
  const std::vector<absl::string_view> segments = absl::StrSplit(path, '.');

  Protobuf::Struct* current = &metadata;

  for (size_t i = 0; i + 1 < segments.size(); ++i) {
    current = (*current->mutable_fields())[std::string(segments[i])].mutable_struct_value();
  }

  if (!segments.empty()) {
    (*current->mutable_fields())[std::string(segments.back())].set_string_value(value);
  }
}

McpFilterStats generateStats(const std::string& prefix, Stats::Scope& scope) {
  const std::string final_prefix = absl::StrCat(prefix, "mcp.");
  return McpFilterStats{MCP_FILTER_STATS(POOL_COUNTER_PREFIX(scope, final_prefix))};
}

const Http::LowerCaseString& traceparentHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "traceparent");
}

const Http::LowerCaseString& tracestateHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "tracestate");
}

const Http::LowerCaseString& baggageHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "baggage");
}

void injectTraceContextIntoHeaders(const Protobuf::Map<std::string, Protobuf::Value>& meta_fields,
                                   Http::RequestHeaderMap& headers) {
  const auto& tp_it = meta_fields.find("traceparent");
  if (tp_it == meta_fields.end() || tp_it->second.kind_case() != Protobuf::Value::kStringValue) {
    return;
  }

  const std::string& tp = tp_it->second.string_value();
  if (!Envoy::Tracing::isValidTraceParent(tp)) {
    return;
  }

  headers.remove(traceparentHeader());
  headers.remove(tracestateHeader());

  headers.setCopy(traceparentHeader(), tp);

  const auto& ts_it = meta_fields.find("tracestate");
  if (ts_it != meta_fields.end() && ts_it->second.kind_case() == Protobuf::Value::kStringValue) {
    const std::string& ts = ts_it->second.string_value();
    if (Envoy::Tracing::isValidTraceState(ts)) {
      headers.setCopy(tracestateHeader(), ts);
    }
  }
}

void injectBaggage(const Protobuf::Map<std::string, Protobuf::Value>& meta_fields,
                   Http::RequestHeaderMap& headers) {
  const auto& bg_it = meta_fields.find("baggage");
  if (bg_it == meta_fields.end() || bg_it->second.kind_case() != Protobuf::Value::kStringValue) {
    return;
  }

  const std::string& bg = bg_it->second.string_value();
  if (Envoy::Tracing::isValidBaggage(bg)) {
    headers.setCopy(baggageHeader(), bg);
  }
}

} // namespace

McpFilterConfig::McpFilterConfig(const envoy::extensions::filters::http::mcp::v3::Mcp& proto_config,
                                 const std::string& stats_prefix, Stats::Scope& scope)
    : traffic_mode_(proto_config.traffic_mode()),
      clear_route_cache_(proto_config.clear_route_cache()),
      propagate_trace_context_(proto_config.has_propagate_trace_context()
                                   ? std::make_optional(proto_config.propagate_trace_context())
                                   : std::nullopt),
      propagate_baggage_(proto_config.has_propagate_baggage()
                             ? std::make_optional(proto_config.propagate_baggage())
                             : std::nullopt),
      max_request_body_size_(proto_config.has_max_request_body_size()
                                 ? proto_config.max_request_body_size().value()
                                 : 8192), // Default: 8KB
      request_storage_mode_(proto_config.request_storage_mode()),
      attribute_source_(proto_config.attribute_source()),
      early_terminate_when_routable_(proto_config.early_terminate_when_routable()),
      max_supported_protocol_version_(
          proto_config.has_max_supported_protocol_version()
              ? std::optional<std::string>(proto_config.max_supported_protocol_version().value())
              : std::nullopt),
      metadata_namespace_(Filters::Common::Mcp::McpConstants::McpfilterNamespace),
      parser_config_(proto_config.has_parser_config()
                         ? McpParserConfig::fromProto(proto_config.parser_config())
                         : McpParserConfig::createDefault()),
      stats_(generateStats(stats_prefix, scope)) {

  parser_config_.setRejectDuplicateKeys(proto_config.has_reject_duplicate_keys()
                                            ? proto_config.reject_duplicate_keys().value()
                                            : false); // Default: last-key-wins / last-win
}

bool McpFilterConfig::isProtocolVersionSupported(absl::string_view version) const {
  if (!max_supported_protocol_version_.has_value()) {
    return true;
  }

  const auto version_index = protocolVersionIndex(version);
  const auto max_version_index = protocolVersionIndex(*max_supported_protocol_version_);

  if (!version_index.has_value() || !max_version_index.has_value()) {
    return false;
  }

  return *version_index <= *max_version_index;
}

bool McpFilter::isValidMcpDeleteRequest(const Http::RequestHeaderMap& headers) const {
  // DELETE is only meaningful for MCP session termination when MCP-Session-Id is present.
  if (headers.getMethodValue() != Http::Headers::get().MethodValues.Delete) {
    return false;
  }
  return !headers.get(kMcpSessionId).empty();
}

bool McpFilter::isValidMcpSseRequest(const Http::RequestHeaderMap& headers) const {
  // Check if this is a GET request for SSE stream
  if (headers.getMethodValue() != Http::Headers::get().MethodValues.Get) {
    return false;
  }

  // Check for Accept header containing text/event-stream
  const auto& accepts = headers.get(Http::CustomHeaders::get().Accept);
  if (accepts.empty()) {
    return false;
  }

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view value = accepts[i]->value().getStringView();
    if (absl::StrContains(value, Http::Headers::get().ContentTypeValues.TextEventStream) ||
        absl::StrContains(value, "*/*")) {
      return true;
    }
  }

  return false;
}

bool McpFilter::isValidMcpPostRequest(const Http::RequestHeaderMap& headers) const {
  // Check if this is a POST request with JSON content.
  // Content-Type is JSON if it is exactly "application/json" or starts with
  // "application/json" (case-insensitively) followed by ';', ' ', '\t', or ','
  // (for parameters like charset or coalesced Content-Type headers).
  // This rejects related but distinct types like application/json-patch+json.
  const absl::string_view content_type = headers.getContentTypeValue();
  const auto& json_ct = Http::Headers::get().ContentTypeValues.Json;
  bool is_json_content_type =
      absl::StartsWithIgnoreCase(content_type, json_ct) &&
      (content_type.size() == json_ct.size() || content_type[json_ct.size()] == ';' ||
       content_type[json_ct.size()] == ' ' || content_type[json_ct.size()] == '\t' ||
       content_type[json_ct.size()] == ',');
  bool is_post_request =
      headers.getMethodValue() == Http::Headers::get().MethodValues.Post && is_json_content_type;

  if (!is_post_request) {
    return false;
  }

  const auto& accepts = headers.get(Http::CustomHeaders::get().Accept);
  if (accepts.empty()) {
    return false;
  }

  // Check for Accept header containing text/event-stream and application/json
  bool has_sse = false;
  bool has_json = false;

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view value = accepts[i]->value().getStringView();
    if (absl::StrContains(value, "*/*")) {
      has_sse = true;
      has_json = true;
    }
    if (!has_sse &&
        absl::StrContains(value, Http::Headers::get().ContentTypeValues.TextEventStream)) {
      has_sse = true;
    }
    if (!has_json && absl::StrContains(value, Http::Headers::get().ContentTypeValues.Json)) {
      has_json = true;
    }
    if (has_sse && has_json) {
      return true;
    }
  }

  return false;
}

envoy::extensions::filters::http::mcp::v3::Mcp::TrafficMode McpFilter::trafficMode() {
  if (!traffic_mode_.has_value()) {
    const auto* override_config =
        Http::Utility::resolveMostSpecificPerFilterConfig<McpOverrideConfig>(decoder_callbacks_);
    traffic_mode_ = override_config ? override_config->trafficMode() : config_->trafficMode();
  }
  return *traffic_mode_;
}

bool McpFilter::shouldRejectRequest() {
  return trafficMode() == envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP;
}

uint32_t McpFilter::getMaxRequestBodySize() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->maxRequestBodySize().has_value()) {
    return override_config->maxRequestBodySize().value();
  }

  return config_->maxRequestBodySize();
}

bool McpFilter::clearRouteCache() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->clearRouteCache().has_value()) {
    return *override_config->clearRouteCache();
  }

  return config_->clearRouteCache();
}

const ParserConfig& McpFilter::parserConfig() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->parserConfig().has_value()) {
    return *override_config->parserConfig();
  }

  return config_->parserConfig();
}

bool McpFilter::shouldStoreToDynamicMetadata() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->requestStorageMode() !=
                             envoy::extensions::filters::http::mcp::v3::Mcp::MODE_UNSPECIFIED) {
    const auto mode = override_config->requestStorageMode();
    return mode == envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA ||
           mode ==
               envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE;
  }

  return config_->shouldStoreToDynamicMetadata();
}

bool McpFilter::shouldStoreToFilterState() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->requestStorageMode() !=
                             envoy::extensions::filters::http::mcp::v3::Mcp::MODE_UNSPECIFIED) {
    const auto mode = override_config->requestStorageMode();
    return mode == envoy::extensions::filters::http::mcp::v3::Mcp::FILTER_STATE ||
           mode ==
               envoy::extensions::filters::http::mcp::v3::Mcp::DYNAMIC_METADATA_AND_FILTER_STATE;
  }

  return config_->shouldStoreToFilterState();
}

bool McpFilter::rejectDuplicateKeys() const {
  const auto* override_config = routeOverride();

  if (override_config && override_config->rejectDuplicateKeys().has_value()) {
    return *override_config->rejectDuplicateKeys();
  }

  return config_->rejectDuplicateKeys();
}

bool McpFilter::canEarlyTerminate() {
  // Stop buffering once the routing attributes (method + name/uri) are collected.
  // Disabled for REJECT_NO_MCP mode, reject_duplicate_keys, trace/baggage
  // propagation, and non-BODY attribute_source, which all need the rest of the
  // body. Single-chunk bodies still take isParsingComplete() (last-key-wins);
  // malformed content in the unparsed tail is not validated at this hop.
  return config_->earlyTerminateWhenRoutable() && !shouldRejectRequest() &&
         config_->attributeSource() == envoy::extensions::filters::http::mcp::v3::Mcp::BODY &&
         !rejectDuplicateKeys() && !config_->propagateTraceContext().has_value() &&
         !config_->propagateBaggage().has_value();
}

bool McpFilter::needsBody() {
  if (config_->attributeSource() != envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS) {
    return true;
  }

  // Mcp-Method and Mcp-Name header semantics are only defined for the
  // new protocol. Legacy requests fall back to body parsing even when
  // attribute_source is HEADERS.
  if (!use_new_spec_semantics_) {
    return true;
  }

  // 2026-07-28 requests must carry params._meta fields that are only visible in
  // the body, so REJECT_NO_MCP always parses it to enforce them.
  if (use_new_spec_semantics_ && shouldRejectRequest()) {
    return true;
  }

  if (!hasCompleteHeaderAttributes()) {
    return true;
  }

  const auto& parser_config = parserConfig();
  const absl::string_view name_path = parser_config.getNameAttributePath(header_method_);

  for (const auto& rule : parser_config.getFieldsForMethod(header_method_)) {
    if (rule.path != "method" && rule.path != name_path) {
      return true;
    }
  }

  if (config_->propagateTraceContext().has_value() || config_->propagateBaggage().has_value() ||
      rejectDuplicateKeys()) {
    return true;
  }

  return false;
}

bool McpFilter::shouldUseNewSpecSemantics() const {
  return protocol_version_.has_value() &&
         *protocol_version_ == Filters::Common::Mcp::McpConstants::MCP_VERSION_2026_07_28;
}

bool McpFilter::hasCompleteHeaderAttributes() const {
  if (header_method_.empty()) {
    return false;
  }

  const absl::string_view name_path = parserConfig().getNameAttributePath(header_method_);

  return name_path.empty() || !header_name_.empty();
}

absl::Status McpFilter::readHeaderAttributes(const Http::RequestHeaderMap& headers) {
  // A repeated header is ambiguous, because this filter and the MCP server may each act on a
  // different line. A value that is not valid UTF-8 cannot equal the corresponding value in the
  // request body, which MCP requires to be UTF-8 encoded. Neither kind of header is used.
  const std::optional<absl::string_view> method = singleHeaderValue(headers, kMcpMethod);
  if (!method.has_value()) {
    return absl::InvalidArgumentError("Repeated Mcp-Method header");
  }
  if (!MessageUtil::isValidUtf8(*method)) {
    return absl::InvalidArgumentError("Mcp-Method header is not valid UTF-8");
  }
  header_method_ = std::string(*method);

  const std::optional<absl::string_view> name = singleHeaderValue(headers, kMcpName);
  if (!name.has_value()) {
    return absl::InvalidArgumentError("Repeated Mcp-Name header");
  }
  std::optional<std::string> decoded_name = decodeMcpHeaderValue(*name);
  if (!decoded_name.has_value()) {
    return absl::InvalidArgumentError("Invalid Base64-encoded Mcp-Name header");
  }
  // Checked after decoding, so that both a literal and a Base64-encoded value are covered.
  if (!MessageUtil::isValidUtf8(*decoded_name)) {
    return absl::InvalidArgumentError("Mcp-Name header is not valid UTF-8");
  }
  header_name_ = *std::move(decoded_name);

  return absl::OkStatus();
}

const McpOverrideConfig* McpFilter::routeOverride() const {
  // TODO(mkbehr): We can latch the McpOverrideConfig in order to do fewer route lookups. The
  // McpOverrideConfig has lifetime equal to the route, so we'll need to take care not to keep a
  // stale pointer if another filter clears the route cache.
  return Http::Utility::resolveMostSpecificPerFilterConfig<McpOverrideConfig>(decoder_callbacks_);
}

Http::FilterHeadersStatus McpFilter::decodeHeaders(Http::RequestHeaderMap& headers,
                                                   bool end_stream) {
  if (trafficMode() == envoy::extensions::filters::http::mcp::v3::Mcp::NOOP) {
    ENVOY_LOG(debug, "MCP filter in NOOP mode, passing through without inspection");
    return Http::FilterHeadersStatus::Continue;
  }

  const auto protocol_version_headers = headers.get(kMcpProtocolVersion);
  if (!protocol_version_headers.empty()) {
    protocol_version_ = std::string(protocol_version_headers[0]->value().getStringView());

    if (!config_->isProtocolVersionSupported(*protocol_version_) && shouldRejectRequest()) {
      sendUnsupportedProtocolVersionReply(*protocol_version_);
      return Http::FilterHeadersStatus::StopIteration;
    }
  }

  use_new_spec_semantics_ = shouldUseNewSpecSemantics();

  if (use_new_spec_semantics_ && shouldRejectRequest()) {
    if (isValidMcpDeleteRequest(headers)) {
      sendMethodNotAllowedReply(
          absl::StrCat("MCP DELETE is not supported for protocol version ",
                       Filters::Common::Mcp::McpConstants::MCP_VERSION_2026_07_28));
      return Http::FilterHeadersStatus::StopIteration;
    }

    if (isValidMcpSseRequest(headers)) {
      sendMethodNotAllowedReply(
          absl::StrCat("MCP GET with SSE is not supported for protocol version ",
                       Filters::Common::Mcp::McpConstants::MCP_VERSION_2026_07_28));
      return Http::FilterHeadersStatus::StopIteration;
    }
  }

  if (isValidMcpDeleteRequest(headers)) {
    is_mcp_request_ = true;
    ENVOY_LOG(debug, "valid MCP DELETE session-termination request, passing through");
    return Http::FilterHeadersStatus::Continue;
  }

  if (isValidMcpSseRequest(headers)) {
    is_mcp_request_ = true;
    ENVOY_LOG(debug, "valid MCP SSE request, passing through");
    return Http::FilterHeadersStatus::Continue;
  }

  if (isValidMcpPostRequest(headers)) {
    is_json_post_request_ = true;
    ENVOY_LOG(debug, "valid MCP Post request");
    if (use_new_spec_semantics_) {
      if (const absl::Status status = readHeaderAttributes(headers); !status.ok()) {
        config_->stats().header_mismatch_.inc();
        if (shouldRejectRequest()) {
          sendHeaderMismatchReply(status.message());
          return Http::FilterHeadersStatus::StopIteration;
        }
      }

      if (header_method_.empty()) {
        config_->stats().header_mismatch_.inc();
        if (shouldRejectRequest()) {
          sendHeaderMismatchReply("Missing required Mcp-Method header");
          return Http::FilterHeadersStatus::StopIteration;
        }
      }

      absl::string_view name_path = ParserConfig::getNameAttributePath(header_method_);

      if (!name_path.empty() && header_name_.empty()) {
        config_->stats().header_mismatch_.inc();
        if (shouldRejectRequest()) {
          sendHeaderMismatchReply("Missing required Mcp-Name header");
          return Http::FilterHeadersStatus::StopIteration;
        }
      }
    }

    if (end_stream) {
      is_mcp_request_ = false;
    } else {
      // Need to buffer the body to check for JSON-RPC 2.0
      is_mcp_request_ = true;

      if (!needsBody()) {
        skip_body_parsing_ = true;
        populateMetadataFromHeaders();
        return Http::FilterHeadersStatus::Continue;
      }

      // Set the buffer limit.
      const uint32_t max_size = getMaxRequestBodySize();
      if (max_size > decoder_callbacks_->bufferLimit()) {
        decoder_callbacks_->setBufferLimit(max_size);
        ENVOY_LOG(debug, "set decoder buffer limit to {} bytes", max_size);
      }

      return Http::FilterHeadersStatus::StopIteration;
    }
  }

  ENVOY_LOG(debug, "after the post check");
  if (!is_mcp_request_ && shouldRejectRequest()) {
    config_->stats().requests_rejected_.inc();
    sendErrorReply("Only MCP traffic is allowed", Filters::Common::Mcp::Status::NoMcp);
    return Http::FilterHeadersStatus::StopIteration;
  }

  ENVOY_LOG(debug, "MCP filter passing through during decoding headers");
  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus McpFilter::decodeData(Buffer::Instance& data, bool end_stream) {
  if (skip_body_parsing_ || !is_json_post_request_ || !is_mcp_request_ || parsing_complete_) {
    return Http::FilterDataStatus::Continue;
  }

  if (!parser_) {
    parser_ = std::make_unique<JsonPathParser>(parserConfig());
  }

  // The parser is only needed while the body is being parsed.
  absl::Cleanup release_parser = [this] {
    if (parsing_complete_ || !is_mcp_request_) {
      parser_.reset();
    }
  };

  ENVOY_LOG(trace, "decodeData: buffer_size={}, already_parsed={}, end_stream={}", data.length(),
            bytes_parsed_, end_stream);

  const uint32_t max_size = getMaxRequestBodySize();
  uint32_t bytes_parsed_in_this_call = 0;
  const bool early_terminate = canEarlyTerminate();

  for (const Buffer::RawSlice& slice : data.getRawSlices()) {
    const char* start = static_cast<const char*>(slice.mem_);
    size_t len = slice.len_;

    if (max_size > 0) {
      len = std::min(len, static_cast<size_t>(max_size - bytes_parsed_));
    }

    if (len > 0) {
      auto status = parser_->parse({start, len});
      bytes_parsed_ += len;
      bytes_parsed_in_this_call += len;

      if (!status.ok()) {
        config_->stats().invalid_json_.inc();
        if (shouldRejectRequest()) {
          sendErrorReply("not a valid JSON", Filters::Common::Mcp::Status::NotJsonRpc);
          return Http::FilterDataStatus::StopIterationNoBuffer;
        } else {
          passthrough_reason_ = Filters::Common::Mcp::Status::NotJsonRpc;
          return completeParsing(data, end_stream);
        }
      }

      // Stop buffering once routing attributes are collected, even if the root
      // object is still open, to avoid buffering a large trailing payload.
      if (early_terminate && parser_->hasAllRequiredFields()) {
        ENVOY_LOG(debug, "mcp early termination: routing attributes collected at {} bytes",
                  bytes_parsed_);
        // Finalize extraction into metadata; the still-open root object's
        // partial-parse error is expected and intentionally ignored.
        const absl::Status finalize_status = parser_->finishParse();
        ENVOY_LOG(trace, "mcp early termination finalize status: {}", finalize_status.message());
        return completeParsing(data, end_stream);
      }
    }

    if (max_size > 0 && bytes_parsed_ == max_size) {
      break;
    }
  }

  // Wait until end_stream (or body size limit truncation) before completing parsing, even after the
  // root JSON object closes, so trailing non-whitespace bytes across slices or chunks are
  // validated.
  const bool has_unparsed_bytes = (bytes_parsed_in_this_call < data.length());
  const bool size_limit_hit = (max_size > 0 && bytes_parsed_ == max_size);
  const bool truncated_by_limit =
      size_limit_hit && (has_unparsed_bytes || (!end_stream && !parser_->isParsingComplete()));

  if (end_stream || truncated_by_limit) {
    if (truncated_by_limit) {
      is_exceeding_limit_ = true;
    }
    const bool root_object_closed = parser_->isParsingComplete();
    auto final_status = parser_->finishParse();
    if (!final_status.ok() && root_object_closed) {
      config_->stats().invalid_json_.inc();
      if (shouldRejectRequest()) {
        sendErrorReply("not a valid JSON", Filters::Common::Mcp::Status::NotJsonRpc);
        return Http::FilterDataStatus::StopIterationNoBuffer;
      }
      passthrough_reason_ = Filters::Common::Mcp::Status::NotJsonRpc;
      return completeParsing(data, end_stream);
    }
    if (!final_status.ok() || truncated_by_limit) {
      if (!shouldRejectRequest()) {
        if (truncated_by_limit) {
          ENVOY_LOG(debug, "size limit hit in PASS_THROUGH mode; proceeding with partial parse");
          passthrough_reason_ = Filters::Common::Mcp::Status::BodyTooLarge;
        } else {
          ENVOY_LOG(debug, "parse error in PASS_THROUGH mode; proceeding");
          passthrough_reason_ = Filters::Common::Mcp::Status::ParseError;
        }
        return completeParsing(data, end_stream);
      }
      Filters::Common::Mcp::Status status = Filters::Common::Mcp::Status::ParseError;
      if (truncated_by_limit) {
        config_->stats().body_too_large_.inc();
        status = Filters::Common::Mcp::Status::BodyTooLarge;
      }
      sendErrorReply("reached end_stream or configured body size, don't get enough data.", status);
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    return completeParsing(data, end_stream);
  }

  return Http::FilterDataStatus::StopIterationAndWatermark;
}

void McpFilter::recordErrorState(absl::string_view error_msg, Filters::Common::Mcp::Status status) {
  ENVOY_STREAM_LOG(debug, "MCP error: {}, status: {}", *decoder_callbacks_, error_msg,
                   statusToString(status));

  status_ = status;
  is_mcp_request_ = false;

  if (shouldStoreToFilterState()) {
    std::string method = parser_ ? parser_->getMethod() : "";
    Protobuf::Struct metadata = parser_ ? parser_->metadata() : Protobuf::Struct();

    auto filter_state_obj = std::make_shared<FilterStateObject>(method, metadata, is_mcp_request_,
                                                                is_exceeding_limit_, status_);

    decoder_callbacks_->streamInfo().filterState()->setData(
        FilterStateObject::FilterStateKey, std::move(filter_state_obj),
        StreamInfo::FilterState::LifeSpan::Request,
        StreamInfo::StreamSharingMayImpactPooling::None);
  }

  if (shouldStoreToDynamicMetadata()) {
    Protobuf::Struct metadata = parser_ ? parser_->metadata() : Protobuf::Struct();
    setDynamicMetadataStatus(std::move(metadata));
  }
}

void McpFilter::sendErrorReply(absl::string_view error_msg, Filters::Common::Mcp::Status status) {
  recordErrorState(error_msg, status);

  decoder_callbacks_->sendLocalReply(Http::Code::BadRequest, error_msg, nullptr, std::nullopt,
                                     statusToString(status));
}

void McpFilter::sendUnsupportedProtocolVersionReply(absl::string_view requested_version) {
  const std::string error_msg =
      absl::StrCat("Unsupported MCP protocol version: ", requested_version);

  const auto status = Filters::Common::Mcp::Status::NotJsonRpc;
  recordErrorState(error_msg, status);

  Protobuf::Struct reply;

  (*reply.mutable_fields())["jsonrpc"].set_string_value("2.0");
  (*reply.mutable_fields())["id"].set_null_value(Protobuf::NULL_VALUE);

  auto* error = (*reply.mutable_fields())["error"].mutable_struct_value();
  (*error->mutable_fields())["code"].set_number_value(-32022);
  (*error->mutable_fields())["message"].set_string_value(error_msg);

  auto* data = (*error->mutable_fields())["data"].mutable_struct_value();

  auto* supported = (*data->mutable_fields())["supported"].mutable_list_value();

  for (const auto version : kKnownProtocolVersions) {
    if (config_->isProtocolVersionSupported(version)) {
      supported->add_values()->set_string_value(version);
    }
  }

  (*data->mutable_fields())["requested"].set_string_value(requested_version);

  const std::string body = MessageUtil::getJsonStringFromMessageOrError(reply);

  decoder_callbacks_->sendLocalReply(
      Http::Code::BadRequest, body,
      [](Http::ResponseHeaderMap& headers) {
        headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
      },
      std::nullopt, statusToString(status));
}

void McpFilter::sendHeaderMismatchReply(absl::string_view error_msg) {
  sendJsonRpcErrorReply(Filters::Common::Mcp::McpConstants::MCP_HEADER_MISMATCH_ERROR_CODE,
                        error_msg);
}

void McpFilter::sendJsonRpcErrorReply(int error_code, absl::string_view error_msg) {
  const auto status = Filters::Common::Mcp::Status::NotJsonRpc;
  recordErrorState(error_msg, status);

  Protobuf::Struct reply;
  (*reply.mutable_fields())["jsonrpc"].set_string_value("2.0");
  auto& id = (*reply.mutable_fields())["id"];

  if (parser_ != nullptr) {
    const Protobuf::Value* request_id =
        parser_->getNestedValue(Filters::Common::Mcp::McpConstants::ID_FIELD);

    if (request_id != nullptr) {
      id.CopyFrom(*request_id);
    } else {
      id.set_null_value(Protobuf::NULL_VALUE);
    }
  } else {
    id.set_null_value(Protobuf::NULL_VALUE);
  }

  auto* error = (*reply.mutable_fields())["error"].mutable_struct_value();

  (*error->mutable_fields())["code"].set_number_value(error_code);
  (*error->mutable_fields())["message"].set_string_value(error_msg);

  const std::string body = MessageUtil::getJsonStringFromMessageOrError(reply);

  decoder_callbacks_->sendLocalReply(
      Http::Code::BadRequest, body,
      [](Http::ResponseHeaderMap& headers) {
        headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
      },
      std::nullopt, statusToString(status));
}

void McpFilter::sendMethodNotAllowedReply(absl::string_view error_msg) {
  decoder_callbacks_->sendLocalReply(
      Http::Code::MethodNotAllowed, error_msg,
      [](Http::ResponseHeaderMap& headers) {
        headers.setCopy(Http::LowerCaseString("allow"), "POST");
      },
      std::nullopt, "");
}

bool McpFilter::headerAttributesMatch() const {
  if (!parser_) {
    return false;
  }

  if (header_method_ != parser_->getMethod()) {
    return false;
  }

  const absl::string_view name_path = parserConfig().getNameAttributePath(header_method_);

  if (!name_path.empty()) {
    const Protobuf::Value* body_name = parser_->getNestedValue(name_path);

    if (body_name == nullptr || body_name->kind_case() != Protobuf::Value::kStringValue ||
        body_name->string_value() != header_name_) {
      return false;
    }
  }

  return true;
}

bool McpFilter::verifyHeaderAttributes() const {
  if (!use_new_spec_semantics_) {
    return true;
  }

  return headerAttributesMatch();
}

bool McpFilter::hasRequiredClientCapabilities() const {
  if (!use_new_spec_semantics_ || parser_->isResponse() ||
      parser_->getNestedValue(Filters::Common::Mcp::McpConstants::ID_FIELD) == nullptr) {
    return true;
  }

  const Protobuf::Value* meta =
      parser_->getNestedValue(Filters::Common::Mcp::McpConstants::Paths::PARAMS_META);
  return meta != nullptr && meta->kind_case() == Protobuf::Value::kStructValue &&
         meta->struct_value().fields().contains(
             std::string(Filters::Common::Mcp::McpConstants::MCP_META_CLIENT_CAPABILITIES_FIELD));
}

McpFilter::ProtocolVersionValidationResult McpFilter::validateProtocolVersion() const {
  if (!use_new_spec_semantics_) {
    return ProtocolVersionValidationResult::Ok;
  }

  if (!protocol_version_.has_value() || !parser_) {
    return ProtocolVersionValidationResult::Missing;
  }

  const Protobuf::Value* meta =
      parser_->getNestedValue(Filters::Common::Mcp::McpConstants::Paths::PARAMS_META);

  if (meta == nullptr || meta->kind_case() != Protobuf::Value::kStructValue) {
    return ProtocolVersionValidationResult::Missing;
  }

  const auto& fields = meta->struct_value().fields();
  const auto it =
      fields.find(std::string(Filters::Common::Mcp::McpConstants::MCP_META_PROTOCOL_VERSION_FIELD));

  if (it == fields.end()) {
    return ProtocolVersionValidationResult::Missing;
  }

  if (it->second.kind_case() != Protobuf::Value::kStringValue) {
    return ProtocolVersionValidationResult::Invalid;
  }

  if (it->second.string_value() != *protocol_version_) {
    return ProtocolVersionValidationResult::Mismatch;
  }

  return ProtocolVersionValidationResult::Ok;
}

Http::FilterDataStatus McpFilter::completeParsing(Buffer::Instance& data, bool end_stream) {
  parsing_complete_ = true;
  is_mcp_request_ = parser_->isValidMcpRequest();

  ENVOY_LOG(debug, "parsing complete: is_mcp={}, bytes_parsed={}", is_mcp_request_, bytes_parsed_);

  // Check for duplicate keys when reject_duplicate_keys is enabled.
  // In REJECT_NO_MCP mode, reject the request with HTTP 400. In PASS_THROUGH
  // mode, withhold all body-derived metadata, filter state, method group,
  // header/version validation, and trace/baggage propagation so downstream
  // consumers cannot act on ambiguous last-key-wins values, while signaling
  // passthrough_reason="mcp_duplicate_keys".
  const bool duplicate_keys_detected = parser_->hasDuplicateKeys() && rejectDuplicateKeys();
  if (duplicate_keys_detected) {
    if (shouldRejectRequest()) {
      config_->stats().duplicate_keys_rejected_.inc();
      sendErrorReply("duplicate JSON keys detected", Filters::Common::Mcp::Status::DuplicateKeys);
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    if (!is_mcp_request_ && parser_->hasSeenMcpKey()) {
      is_mcp_request_ = true;
    }
    config_->stats().duplicate_keys_passthrough_.inc();
    passthrough_reason_ = Filters::Common::Mcp::Status::DuplicateKeys;
  }

  if (!is_mcp_request_ && shouldRejectRequest()) {
    sendErrorReply("request must be a valid JSON-RPC 2.0 message for MCP",
                   Filters::Common::Mcp::Status::NotJsonRpc);
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  if (!duplicate_keys_detected) {
    const auto version_validation = validateProtocolVersion();

    if (version_validation == ProtocolVersionValidationResult::Mismatch) {
      config_->stats().header_mismatch_.inc();

      if (shouldRejectRequest()) {
        sendHeaderMismatchReply("MCP-Protocol-Version header does not match request body");

        return Http::FilterDataStatus::StopIterationNoBuffer;
      }
    }

    if (!verifyHeaderAttributes()) {
      config_->stats().header_mismatch_.inc();

      if (shouldRejectRequest()) {
        sendHeaderMismatchReply("MCP header attributes do not match request body");

        return Http::FilterDataStatus::StopIterationNoBuffer;
      }
    }

    if (shouldRejectRequest() &&
        (version_validation == ProtocolVersionValidationResult::Invalid ||
         (version_validation == ProtocolVersionValidationResult::Missing &&
          !parser_->isResponse() &&
          parser_->getNestedValue(Filters::Common::Mcp::McpConstants::ID_FIELD) != nullptr))) {
      sendJsonRpcErrorReply(
          Filters::Common::Mcp::McpConstants::JSONRPC_INVALID_PARAMS_ERROR_CODE,
          absl::StrCat("Missing or invalid params._meta field: ",
                       Filters::Common::Mcp::McpConstants::MCP_META_PROTOCOL_VERSION_FIELD));
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }

    if (shouldRejectRequest() && !hasRequiredClientCapabilities()) {
      sendJsonRpcErrorReply(
          Filters::Common::Mcp::McpConstants::JSONRPC_INVALID_PARAMS_ERROR_CODE,
          absl::StrCat("Missing required params._meta field: ",
                       Filters::Common::Mcp::McpConstants::MCP_META_CLIENT_CAPABILITIES_FIELD));
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
  }

  Protobuf::Struct metadata = parser_->metadata();

  std::string effective_method = parser_->getMethod();

  // Clear all body-derived metadata (including custom ParserConfig attributes,
  // `method`, `params`, `id`, and `jsonrpc`) when duplicate JSON keys are
  // detected under reject_duplicate_keys so neither dynamic metadata nor
  // filter state exposes untrusted last-key-wins values.
  // `setDynamicMetadataStatus()` still publishes `status`, `is_mcp_request`,
  // and `passthrough_reason`.
  if (duplicate_keys_detected) {
    metadata.Clear();
    effective_method.clear();
  }

  if (!duplicate_keys_detected && use_new_spec_semantics_ &&
      config_->attributeSource() == envoy::extensions::filters::http::mcp::v3::Mcp::HEADERS) {
    if (!header_method_.empty()) {
      effective_method = header_method_;
      (*metadata.mutable_fields())["method"].set_string_value(header_method_);
    }

    const absl::string_view name_path = parserConfig().getNameAttributePath(header_method_);

    if (!header_name_.empty() && !name_path.empty()) {
      setNestedStringValue(metadata, name_path, header_name_);
    }
  }

  // For JSON-RPC responses (no method field), set a synthetic method so the
  // router can identify and dispatch them.
  if (!duplicate_keys_detected && is_mcp_request_ && parser_->isResponse()) {
    (*metadata.mutable_fields())["method"].set_string_value(
        Filters::Common::Mcp::McpConstants::Methods::JSONRPC_RESPONSE);
  }

  const ParserConfig& active_parser_config = parserConfig();
  const std::string& group_metadata_key = active_parser_config.groupMetadataKey();
  if (!duplicate_keys_detected && !group_metadata_key.empty()) {
    std::string method_group = active_parser_config.getMethodGroup(effective_method);
    (*metadata.mutable_fields())[group_metadata_key].set_string_value(method_group);
    ENVOY_LOG(debug, "MCP filter set method group: {}={}", group_metadata_key, method_group);
  }

  // Handle tracing field extraction and header injection.
  if (!duplicate_keys_detected &&
      (config_->propagateTraceContext().has_value() || config_->propagateBaggage().has_value())) {
    const Protobuf::Value* meta_value =
        parser_->getNestedValue(Filters::Common::Mcp::McpConstants::Paths::PARAMS_META);
    auto headers = decoder_callbacks_->requestHeaders();
    if (meta_value != nullptr && meta_value->has_struct_value() && headers.has_value()) {
      const auto& meta_fields = meta_value->struct_value().fields();
      if (config_->propagateTraceContext().has_value()) {
        injectTraceContextIntoHeaders(meta_fields, *headers);
        maybeReparentActiveSpan(meta_fields, *headers, data, end_stream);
      }

      if (config_->propagateBaggage().has_value()) {
        injectBaggage(meta_fields, *headers);
      }
    }
  }

  const bool has_metadata = !metadata.fields().empty();
  const bool should_store_metadata = has_metadata || is_exceeding_limit_ ||
                                     status_ != Filters::Common::Mcp::Status::Ok ||
                                     passthrough_reason_.has_value();

  if (should_store_metadata) {
    if (shouldStoreToFilterState()) {
      auto filter_state_obj = std::make_shared<FilterStateObject>(
          effective_method, metadata, is_mcp_request_, is_exceeding_limit_, status_);
      decoder_callbacks_->streamInfo().filterState()->setData(
          FilterStateObject::FilterStateKey, std::move(filter_state_obj),
          StreamInfo::FilterState::LifeSpan::Request,
          StreamInfo::StreamSharingMayImpactPooling::None);
    }

    if (shouldStoreToDynamicMetadata()) {
      setDynamicMetadataStatus(std::move(metadata));
    }

    if (clearRouteCache()) {
      if (auto cb = decoder_callbacks_->downstreamCallbacks(); cb.has_value()) {
        cb->clearRouteCache();
        ENVOY_LOG(debug, "MCP filter cleared route cache for metadata-based routing");
      }
    }
  }
  return Http::FilterDataStatus::Continue;
}

void McpFilter::populateMetadataFromHeaders() {
  Protobuf::Struct metadata;

  if (!header_method_.empty()) {
    (*metadata.mutable_fields())["method"].set_string_value(header_method_);
  }

  if (!header_name_.empty()) {
    const absl::string_view name_path = parserConfig().getNameAttributePath(header_method_);

    if (!name_path.empty()) {
      setNestedStringValue(metadata, name_path, header_name_);
    }
  }

  const std::string& group_metadata_key = parserConfig().groupMetadataKey();
  if (!group_metadata_key.empty() && !header_method_.empty()) {
    (*metadata.mutable_fields())[group_metadata_key].set_string_value(
        parserConfig().getMethodGroup(header_method_));
  }

  if (shouldStoreToFilterState()) {
    auto filter_state_obj = std::make_shared<FilterStateObject>(
        header_method_, metadata, is_mcp_request_, is_exceeding_limit_, status_);

    decoder_callbacks_->streamInfo().filterState()->setData(
        FilterStateObject::FilterStateKey, std::move(filter_state_obj),
        StreamInfo::FilterState::LifeSpan::Request,
        StreamInfo::StreamSharingMayImpactPooling::None);
  }

  if (shouldStoreToDynamicMetadata()) {
    setDynamicMetadataStatus(std::move(metadata));
  }

  if (clearRouteCache()) {
    if (auto cb = decoder_callbacks_->downstreamCallbacks(); cb.has_value()) {
      cb->clearRouteCache();
      ENVOY_LOG(debug, "MCP filter cleared route cache for metadata-based routing");
    }
  }
}

void McpFilter::setDynamicMetadataStatus(Protobuf::Struct metadata) {
  (*metadata.mutable_fields())[Filters::Common::Mcp::McpConstants::STATUS].set_string_value(
      statusToString(status_));
  (*metadata.mutable_fields())[Filters::Common::Mcp::McpConstants::IS_MCP_REQUEST].set_bool_value(
      is_mcp_request_);
  if (is_exceeding_limit_) {
    (*metadata.mutable_fields())[Filters::Common::Mcp::McpConstants::IS_EXCEEDING_LIMIT]
        .set_bool_value(true);
  }
  if (passthrough_reason_.has_value()) {
    (*metadata.mutable_fields())[Filters::Common::Mcp::McpConstants::PASSTHROUGH_REASON]
        .set_string_value(statusToString(passthrough_reason_.value()));
  }
  decoder_callbacks_->streamInfo().setDynamicMetadata(config_->metadataNamespace(), metadata);
  ENVOY_STREAM_LOG(debug, "MCP filter set dynamic metadata: {}", *decoder_callbacks_,
                   metadata.DebugString());
}

// Reparents the active span if permitted by `TraceContextPropagationConfig`. Also rewrites the
// request body in `data` if permitted, so that upstream spans are parented beneath the active span.
// Updates the Content-Length header after successfully rewriting the request body.
//
// This is necessary because MCP version 2026-07-28 puts the traceparent in the body instead of a
// header. If the traceparent was not duplicated in a header, the active span was created without
// the necessary context, meaning its trace ID and parent ID are based on nothing, and are therefore
// disconnected from the body's traceparent. Left unchecked, this would break the distributed trace.
//
// To ensure the distributed trace is coherent, we reparent the active span below the body's
// traceparent. We must rewrite the body so any upstream spans are descendants of the active span.
void McpFilter::maybeReparentActiveSpan(
    const Protobuf::Map<std::string, Protobuf::Value>& meta_fields, Http::RequestHeaderMap& headers,
    Buffer::Instance& data, bool end_stream) {
  bool update_parent = false;
  bool rewrite_body_and_headers = false;

  switch (config_->propagateTraceContext()->mode()) {
  case TraceContextPropagationConfig::COPY:
    break;
  case TraceContextPropagationConfig::COPY_AND_REPARENT_SPAN:
    update_parent = true;
    break;
  case TraceContextPropagationConfig::REWRITE_AND_REPARENT_SPAN:
    update_parent = true;
    rewrite_body_and_headers = true;
    break;
  default:
    ENVOY_LOG_EVERY_POW_2(warn,
                          "Unrecognized trace context propagation mode ({}), defaulting to COPY",
                          absl::StrCat(config_->propagateTraceContext()->mode()));
  }
  if (!update_parent) {
    ENVOY_LOG(debug, "Not reparenting active span due to update_parent");
    return;
  }

  Tracing::Span& active_span = decoder_callbacks_->activeSpan();
  const std::string new_parent_id = active_span.getSpanId();
  if (new_parent_id.empty()) {
    ENVOY_LOG(debug, "Not reparenting active span because new_parent_id is empty");
    return;
  }
  if (!meta_fields.contains(Filters::Common::Mcp::McpConstants::TRACEPARENT_FIELD)) {
    ENVOY_LOG(debug, "Not reparenting active span because meta_fields has no traceparent");
    return;
  }

  active_span.updateParent(Tracing::HttpTraceContext(headers),
                           /*preserve_headers=*/!rewrite_body_and_headers);

  if (!rewrite_body_and_headers) {
    return;
  }
  decoder_callbacks_->addDecodedData(data, /*streaming_filter=*/true);

  Buffer::Instance* decoding_buffer = nullptr;
  decoder_callbacks_->modifyDecodingBuffer(
      [&decoding_buffer](Buffer::Instance& b) { decoding_buffer = &b; });
  ASSERT(decoding_buffer != nullptr);

  const uint64_t original_length = decoding_buffer->length();
  if (absl::Status status = JsonPathParser::rewriteTraceContext(*decoding_buffer, new_parent_id,
                                                                active_span.getTracestate());
      !status.ok()) {
    ENVOY_LOG_EVERY_POW_2(warn, "MCP filter failed to rewrite traceparent: {}", status.ToString());
    return;
  } else if (end_stream) {
    headers.setContentLength(decoding_buffer->length());
  } else if (headers.ContentLength() != nullptr) {
    const uint64_t rewritten_length{decoding_buffer->length()};
    if (rewritten_length != original_length) {
      uint64_t content_length = 0;
      if (!absl::SimpleAtoi(headers.getContentLengthValue(), &content_length)) {
        headers.removeContentLength();
      } else if (rewritten_length > original_length) {
        const uint64_t increase = rewritten_length - original_length;
        if (content_length <= std::numeric_limits<uint64_t>::max() - increase) {
          headers.setContentLength(content_length + increase);
        } else {
          headers.removeContentLength();
        }
      } else {
        const uint64_t decrease = original_length - rewritten_length;
        if (content_length >= decrease) {
          headers.setContentLength(content_length - decrease);
        } else {
          headers.removeContentLength();
        }
      }
    }
  }
}

} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
