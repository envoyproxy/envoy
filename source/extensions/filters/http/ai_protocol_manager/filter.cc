#include "source/extensions/filters/http/ai_protocol_manager/filter.h"

#include <algorithm>
#include <memory>
#include <utility>

#include "envoy/common/exception.h"
#include "envoy/data/ai/v3/token_usage.pb.h"
#include "envoy/http/codes.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/utility.h"
#include "source/common/config/utility.h"
#include "source/common/coroutine/dispatcher_executor.h"
#include "source/common/coroutine/launch.h"
#include "source/common/grpc/common.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/api_bindings.h"
#include "source/extensions/filters/http/ai_protocol_manager/chain_writer.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_chain_bridge.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/ingestion_buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_protocol_adapter.h"
#include "source/extensions/filters/http/ai_protocol_manager/schema.h"
#include "source/extensions/filters/http/ai_protocol_manager/stream_payload.h"

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

namespace {

constexpr absl::string_view DefaultTokenUsageNamespace{"envoy.ai.token_usage"};
constexpr absl::string_view SseContentType{"text/event-stream"};
// Sized so that ordinary OpenAI Responses API terminal lifecycle events --
// which embed the complete response object, generated output included -- are
// extracted by default; see the proto for the rationale.
constexpr uint32_t DefaultMaxSseEventSize = 1024 * 1024;
constexpr uint32_t DefaultMaxJsonBodySize = 4 * 1024 * 1024;
// Far above ordinary streams (hundreds to low thousands of events) while
// bounding the parse work a lifetime event flood can extract; see the proto.
constexpr uint32_t DefaultMaxParsedSseEvents = 65536;

// HTTP Content-Type is case-insensitive and may carry parameters
// (`application/json; charset=utf-8`).
bool contentTypeMatches(absl::string_view content_type, absl::string_view expected) {
  const absl::string_view normalized = StringUtil::trim(StringUtil::cropRight(content_type, ";"));
  return absl::EqualsIgnoreCase(normalized, expected);
}

// Unframed HTTP JSON (`application/json` or any `+json` structured-syntax suffix),
// excluding length-prefixed framed RPC envelopes (`application/grpc+json`,
// `application/grpc-web+json`, base64-encoded `application/grpc-web-text+json`,
// `application/connect+json`) and multi-document streaming JSON
// (`application/stream+json`). Parameters and case are ignored.
bool isUnframedJsonContentType(absl::string_view content_type) {
  const absl::string_view normalized = StringUtil::trim(StringUtil::cropRight(content_type, ";"));
  if (absl::EqualsIgnoreCase(normalized, "application/json")) {
    return true;
  }
  if (!absl::EndsWithIgnoreCase(normalized, "+json")) {
    return false;
  }
  return !absl::StartsWithIgnoreCase(normalized, "application/grpc+") &&
         !absl::StartsWithIgnoreCase(normalized, "application/grpc-web+") &&
         !absl::StartsWithIgnoreCase(normalized, "application/grpc-web-text+") &&
         !absl::StartsWithIgnoreCase(normalized, "application/connect+") &&
         !absl::EqualsIgnoreCase(normalized, "application/stream+json");
}

// Whether the request carries an unframed HTTP JSON body that can be held to
// end of stream without stalling. A full-duplex or tunnel stream -- gRPC or
// Connect streaming, an upgrade, CONNECT -- may wait on a response the held
// upstream cannot produce, and non-JSON media types (e.g. multipart/form-data,
// form-encoded, binary uploads) cannot be parsed by the JSON parser.
bool canHoldJsonRequest(const Http::RequestHeaderMap& headers) {
  if (Grpc::Common::isGrpcRequestHeaders(headers) ||
      Grpc::Common::isConnectStreamingRequestHeaders(headers) ||
      Http::Utility::isUpgrade(headers) || Http::HeaderUtility::isConnect(headers)) {
    return false;
  }
  return isUnframedJsonContentType(headers.getContentTypeValue());
}

// Whether a response carries an unframed unary JSON body (`application/json`
// or a `+json` structured-syntax suffix, excluding gRPC / gRPC-Web /
// gRPC-Web-Text / Connect streaming envelopes, `application/stream+json`, and
// upgraded connections).
bool isJsonResponse(const Http::ResponseHeaderMap& headers, bool end_stream) {
  if (Grpc::Common::isGrpcResponseHeaders(headers, end_stream) ||
      Grpc::Common::isConnectStreamingResponseHeaders(headers)) {
    return false;
  }
  if (Http::Utility::isUpgrade(headers)) {
    return false;
  }
  return isUnframedJsonContentType(headers.getContentTypeValue());
}

// Parsing and extraction require an unencoded body: every entry and
// comma-separated coding of the (repeatable) Content-Encoding header must be
// `identity`.
bool contentEncodingIsIdentity(const Http::HeaderMap& headers) {
  const auto entries = headers.get(Http::CustomHeaders::get().ContentEncoding);
  for (size_t i = 0; i < entries.size(); ++i) {
    // keep_empty_string=true rejects malformed values like `identity,,`.
    for (const absl::string_view coding : StringUtil::splitToken(
             entries[i]->value().getStringView(), ",", /*keep_empty_string=*/true)) {
      if (!absl::EqualsIgnoreCase(StringUtil::trim(coding), "identity")) {
        return false;
      }
    }
  }
  return true;
}

// Converts the finalized accumulator once into the authoritative typed
// record (envoy.data.ai.v3.TokenUsage). A record with no counts at all is
// status-only and publishes as FAILED.
envoy::data::ai::v3::TokenUsage typedUsage(const TokenUsage& usage, bool degraded) {
  envoy::data::ai::v3::TokenUsage typed;
  typed.set_llm_protocol(protocolToProto(usage.llm_protocol));
  if (!usage.model.empty()) {
    typed.set_model(usage.model);
  }
  const auto set = [](const std::optional<uint64_t>& value, auto setter) {
    if (value.has_value()) {
      setter(value.value());
    }
  };
  set(usage.input_tokens, [&typed](uint64_t v) { typed.mutable_input_tokens()->set_value(v); });
  set(usage.output_tokens, [&typed](uint64_t v) { typed.mutable_output_tokens()->set_value(v); });
  set(usage.total_tokens, [&typed](uint64_t v) { typed.mutable_total_tokens()->set_value(v); });
  set(usage.cached_input_tokens, [&typed](uint64_t v) {
    typed.mutable_input_token_details()->mutable_cached_tokens()->set_value(v);
  });
  set(usage.cache_creation_input_tokens, [&typed](uint64_t v) {
    typed.mutable_input_token_details()->mutable_cache_creation_tokens()->set_value(v);
  });
  set(usage.tool_use_input_tokens, [&typed](uint64_t v) {
    typed.mutable_input_token_details()->mutable_tool_use_tokens()->set_value(v);
  });
  set(usage.reasoning_tokens, [&typed](uint64_t v) {
    typed.mutable_output_token_details()->mutable_reasoning_tokens()->set_value(v);
  });
  set(usage.provider_total_tokens,
      [&typed](uint64_t v) { typed.mutable_provider_total_tokens()->set_value(v); });
  if (!usage.hasAny()) {
    typed.set_extraction_status(envoy::data::ai::v3::TokenUsage::FAILED);
  } else {
    typed.set_extraction_status(degraded ? envoy::data::ai::v3::TokenUsage::PARTIAL
                                         : envoy::data::ai::v3::TokenUsage::COMPLETE);
  }
  return typed;
}

// The bindings some filter of `filters` applies.
BindingUse bindingsApplied(const std::vector<AiFilterSharedPtr>& filters) {
  BindingUse applied;
  for (const AiFilterSharedPtr& filter : filters) {
    const BindingUse use = filter->bindingUse();
    applied.request = applied.request || use.request;
    applied.response = applied.response || use.response;
  }
  return applied;
}

// The binding one side of a route declares; null when it declares none. A binding describes how
// the side carries its API, so it needs the side to name one.
template <class SidePerRoute>
absl::StatusOr<LlmBindingConstSharedPtr> routeBinding(absl::string_view side,
                                                      const SidePerRoute& proto) {
  if (!proto.has_binding()) {
    return nullptr;
  }
  if (proto.llm_protocol() == envoy::type::ai::v3::LLM_PROTOCOL_UNSPECIFIED) {
    return absl::InvalidArgumentError(absl::StrCat(side, ".binding needs ", side, ".llm_protocol"));
  }
  absl::StatusOr<LlmBindingConstSharedPtr> binding = LlmBinding::create(proto.binding());
  if (!binding.ok()) {
    return absl::InvalidArgumentError(absl::StrCat(side, ".binding: ", binding.status().message()));
  }
  return binding;
}

} // namespace

absl::StatusOr<std::unique_ptr<RouteConfig>> RouteConfig::create(const PerRouteProto& proto) {
  absl::StatusOr<LlmBindingConstSharedPtr> request_binding =
      routeBinding("request", proto.request());
  if (!request_binding.ok()) {
    return request_binding.status();
  }
  absl::StatusOr<LlmBindingConstSharedPtr> response_binding =
      routeBinding("response", proto.response());
  if (!response_binding.ok()) {
    return response_binding.status();
  }
  return std::unique_ptr<RouteConfig>(
      new RouteConfig(proto, *std::move(request_binding), *std::move(response_binding)));
}

FilterConfig::FilterConfig(
    const envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager& proto,
    Stats::Scope& scope, AiFilterFactories ai_filter_factories,
    ExternalBufferFactorySharedPtr buffer_factory)
    : stats_(AiProtocolManagerStats{
          ALL_AI_PROTOCOL_MANAGER_STATS(POOL_COUNTER_PREFIX(scope, "ai_protocol_manager."))}),
      request_handling_enabled_(proto.has_request_handling()),
      parse_unconfigured_routes_(proto.request_handling().parse_unconfigured_routes()),
      always_serialize_request_(
          proto.request_handling().reserialize_body() ==
          envoy::extensions::filters::http::ai_protocol_manager::v3::RequestHandling::ALWAYS),
      inline_string_threshold_bytes_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          proto.request_handling().limits(), inline_string_threshold_bytes,
          JsonWithExtBufParser::kDefaultInlineStringThresholdBytes)),
      max_in_memory_bytes_(
          proto.request_handling().limits().has_max_in_memory_bytes()
              ? std::optional<uint32_t>(
                    proto.request_handling().limits().max_in_memory_bytes().value())
              : std::nullopt),
      token_usage_enabled_(proto.response_handling().has_token_usage()),
      include_unconfigured_routes_(
          proto.response_handling().token_usage().include_unconfigured_routes()),
      default_llm_protocol_(
          protocolFromProto(proto.response_handling().token_usage().default_llm_protocol())),
      metadata_namespace_(proto.response_handling().token_usage().metadata_namespace().empty()
                              ? std::string(DefaultTokenUsageNamespace)
                              : proto.response_handling().token_usage().metadata_namespace()),
      synthesize_usage_trailers_(proto.response_handling().token_usage().usage_signal() ==
                                 envoy::extensions::filters::http::ai_protocol_manager::v3::
                                     TokenUsageExtraction::SYNTHESIZE_TRAILERS),
      max_sse_event_size_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto.response_handling().token_usage().limits(),
                                          max_sse_event_size, DefaultMaxSseEventSize)),
      max_json_body_size_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto.response_handling().token_usage().limits(),
                                          max_json_body_size, DefaultMaxJsonBodySize)),
      max_parsed_sse_events_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto.response_handling().token_usage().limits(),
                                          max_parsed_sse_events, DefaultMaxParsedSseEvents)),
      ai_filter_factories_(std::move(ai_filter_factories)),
      buffer_factory_(std::move(buffer_factory)) {
  ASSERT(buffer_factory_ != nullptr);
}

absl::StatusOr<FilterConfigSharedPtr> FilterConfig::create(
    const envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager& proto,
    Server::Configuration::ServerFactoryContext& context, Stats::Scope& scope,
    ExternalBufferFactorySharedPtr buffer_factory) {
  if (proto.filters_size() > 0 && !proto.has_request_handling()) {
    return absl::InvalidArgumentError("ai_protocol_manager: filters require request_handling");
  }
  AiFilterFactories factories;
  for (const auto& entry : proto.filters()) {
    auto* factory =
        Config::Utility::getAndCheckFactory<AiFilterConfigFactory>(entry, /*is_optional=*/true);
    if (factory == nullptr) {
      return absl::InvalidArgumentError(
          fmt::format("ai_protocol_manager: unknown AI filter '{}' with type URL '{}'",
                      entry.name(), Config::Utility::getFactoryType(entry.typed_config())));
    }
    const ProtobufTypes::MessagePtr config = factory->createEmptyConfigProto();
    RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        entry.typed_config(), context.messageValidationVisitor(), *config));
    absl::StatusOr<AiFilterFactoryCb> cb = factory->createAiFilterFactory(*config, context, scope);
    RETURN_IF_NOT_OK_REF(cb.status());
    factories.push_back(std::move(cb.value()));
  }
  return std::make_shared<const FilterConfig>(proto, scope, std::move(factories),
                                              std::move(buffer_factory));
}

void AiProtocolManagerFilter::onDestroy() {
  payload_rejected_ = true;
  encode_rejected_ = true;
  if (std::optional<Coroutine::DetachedHandle> handle = std::move(passthrough_handle_);
      handle.has_value()) {
    handle->cancel();
  }
  if (encode_bridge_ != nullptr) {
    encode_bridge_->detachFromFilterChain();
  }
  if (filter_manager_ != nullptr) {
    filter_manager_->cancel();
  }
  if (decode_bridge_ != nullptr) {
    // Detach the bridge so all registered IngestionBufferManagers on this path are detached and
    // their callbacks disarmed.
    decode_bridge_->detachFromFilterChain();
  }
  decode_payload_reader_.reset();
}

Http::FilterHeadersStatus AiProtocolManagerFilter::decodeHeaders(Http::RequestHeaderMap& headers,
                                                                 bool end_stream) {
  request_headers_ = &headers;
  // Request-side processing is off entirely; per-route declarations still
  // matter to the encode path, which resolves them itself.
  if (!config_->requestHandlingEnabled()) {
    return Http::FilterHeadersStatus::Continue;
  }

  // A headers-only request carries no payload to inspect, so there is nothing to
  // hold the chain for: let the headers flow. (Pausing here would also deadlock,
  // since no body would ever arrive to drive the replay that releases them.)
  if (end_stream) {
    return Http::FilterHeadersStatus::Continue;
  }

  // Only hold unframed HTTP JSON payloads: full-duplex/tunnel streams (gRPC,
  // Connect streaming, upgrades, CONNECT) can stall if held, and non-JSON
  // content types (e.g. multipart/form-data, form-encoded, binary uploads)
  // cannot be parsed by the JSON parser.
  if (!canHoldJsonRequest(headers)) {
    ENVOY_LOG(trace, "ai_protocol_manager: skipping non-JSON, full-duplex, or tunnel request");
    return Http::FilterHeadersStatus::Continue;
  }

  // Copy what the route declared; see the note on request_mode_ for why the
  // config is not held by pointer. Resolve eligibility before mutating state so
  // skipped requests (including compressed ones) leave filter state untouched.
  const RouteConfig* route_config =
      Http::Utility::resolveMostSpecificPerFilterConfig<RouteConfig>(decoder_callbacks_);
  const bool route_has_request = route_config != nullptr && route_config->hasRequest();
  const LLMProtocol route_api =
      route_has_request ? route_config->requestProtocol() : LLMProtocol::Unspecified;

  // Check if an earlier filter set the request API in filter state. It overrides a
  // route-level API, or marks the request as an AI endpoint on unconfigured routes.
  StreamInfo::FilterState& filter_state = *decoder_callbacks_->streamInfo().filterState();
  const LLMProtocol filter_state_api = RequestLlmProtocol::fromFilterState(filter_state);
  const LLMProtocol effective_request_protocol =
      filter_state_api != LLMProtocol::Unspecified ? filter_state_api : route_api;

  // Classify how to handle this JSON request:
  // - Named wire API (from route or filter state) -> Strict (malformed JSON -> 400).
  // - Unnamed per-route `request {}` or `parse_unconfigured_routes` -> BestEffort
  //   (malformed JSON fails open).
  // - Otherwise -> Skip.
  RequestMode mode = RequestMode::Skip;
  if (effective_request_protocol != LLMProtocol::Unspecified) {
    mode = RequestMode::Strict;
  } else if (route_has_request || config_->parseUnconfiguredRoutes()) {
    mode = RequestMode::BestEffort;
  }

  // TODO(penguingao): on best-effort parse failure, flush buffered headers/body immediately
  // and stream the rest through instead of buffering until end-of-stream.
  if (mode == RequestMode::Skip) {
    ENVOY_LOG(trace, "ai_protocol_manager: route has no payload to inspect, passing through");
    return Http::FilterHeadersStatus::Continue;
  }

  // Compressed bodies cannot be JSON-parsed here: unless a decompressor filter
  // runs ahead of this filter on the decode path, skip holding the request
  // rather than rejecting compressed bytes with a 400.
  if (!contentEncodingIsIdentity(headers)) {
    config_->stats().request_unsupported_content_encoding_.inc();
    ENVOY_LOG(debug, "ai_protocol_manager: skipping request with non-identity content-encoding");
    return Http::FilterHeadersStatus::Continue;
  }

  request_mode_ = mode;
  request_protocol_ = effective_request_protocol;
  if (route_config != nullptr) {
    route_response_protocol_ = route_config->responseProtocol();
    route_request_binding_ = route_config->requestBinding();
    route_response_binding_ = route_config->responseBinding();
  }

  if (request_mode_ == RequestMode::Strict) {
    if (filter_state_api == LLMProtocol::Unspecified) {
      // Write the route's API to filter state so an upstream filter chain instance
      // (which cannot access per-route config) can still read the client's API.
      filter_state.setData(FilterStateKeys::LlmProtocolRequest,
                           std::make_shared<RequestLlmProtocol>(route_api),
                           StreamInfo::FilterState::LifeSpan::FilterChain);
    } else if (route_api != LLMProtocol::Unspecified && filter_state_api != route_api) {
      // The route's binding is how its clients carry the route's API, so it lapses for another.
      route_request_binding_ = nullptr;
    }
    ENVOY_LOG(debug, "ai_protocol_manager: strict AI endpoint with request API {}",
              llmProtocolName(request_protocol_));
  }

  // Resolve the client binding once for every AI filter, failing fast on unparseable filter state.
  absl::StatusOr<LlmBindingConstSharedPtr> named_binding =
      LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingRequest);
  if (!named_binding.ok()) {
    ENVOY_LOG(debug, "ai_protocol_manager: rejecting request: filter state `{}`: {}",
              FilterStateKeys::BindingRequest, named_binding.status().message());
    config_->stats().request_binding_error_.inc();
    payload_rejected_ = true;
    decoder_callbacks_->sendLocalReply(
        Http::Code::InternalServerError,
        absl::StrCat("ai_protocol_manager: filter state `", FilterStateKeys::BindingRequest,
                     "`: ", named_binding.status().message()),
        nullptr, std::nullopt, "ai_protocol_manager_invalid_request_binding");
    return Http::FilterHeadersStatus::StopIteration;
  }
  if (*named_binding != nullptr) {
    request_binding_ = *std::move(named_binding);
  } else if (route_request_binding_ != nullptr) {
    request_binding_ = route_request_binding_;
    // Mirror LlmProtocolRequest so an upstream instance without route config sees the binding.
    filter_state.setData(FilterStateKeys::BindingRequest,
                         std::make_shared<LlmBindingObject>(route_request_binding_),
                         StreamInfo::FilterState::LifeSpan::FilterChain);
  }

  JsonWithExtBufParser::Config parser_config;
  parser_config.inline_string_threshold_bytes = inlineStringThresholdBytes();
  request_parser_ = std::make_unique<JsonWithExtBufParser>(parser_config);
  const uint64_t decoder_limit = decoder_callbacks_->decoderBufferLimit();
  uint64_t max_in_memory_bytes = decoder_limit;
  uint64_t bridge_buffer_limit = decoder_limit;
  if (const std::optional<uint32_t> configured = config_->maxInMemoryBytes();
      configured.has_value()) {
    const uint64_t limit = *configured;
    max_in_memory_bytes = decoder_limit > 0 ? std::min(limit, decoder_limit) : limit;
    if (limit > 0) {
      // Cap ingest back-pressure at twice the spill threshold (up to decoder_limit) so
      // double-buffering (one write in flight while the next chunk accumulates) stays bounded
      // without tripping back-pressure on every chunk.
      const uint64_t double_limit = 2 * limit;
      bridge_buffer_limit =
          decoder_limit > 0 ? std::min(double_limit, decoder_limit) : double_limit;
    }
  }
  // Built here, not at setDecoderFilterCallbacks(), so a pass-through stream pays
  // for none of it: constructing it subscribes to upstream watermarks and claims
  // a schedulable callback.
  decode_bridge_ = std::make_unique<DecoderFilterChainBridge>(*decoder_callbacks_, config_->stats(),
                                                              bridge_buffer_limit);
  // A request small enough to stay within the in-memory threshold (the stream's decoder buffer
  // limit by default, or the configured max_in_memory_bytes cap) is held in memory and forwarded
  // from there without storage IO. Past that point it spills to the external buffer.
  decode_ingestion_buffer_manager_ =
      std::make_unique<IngestionBufferManager>(IngestionBufferManager::Config{max_in_memory_bytes},
                                               config_->bufferFactory(), *decode_bridge_);
  decode_chain_writer_ = std::make_unique<ChainWriter>(*decode_bridge_);

  // Pin the headers so routing and admission filters do not act on them before
  // the payload is offloaded. decodeData() still fires while iteration is stopped
  // here; the headers are released when replay injects the first body frame (or,
  // for an empty/trailer-only body, when the manager continues iteration).
  ENVOY_LOG(trace, "ai_protocol_manager: holding headers until payload is offloaded");
  return Http::FilterHeadersStatus::StopIteration;
}

uint32_t AiProtocolManagerFilter::inlineStringThresholdBytes() const {
  // The filter's configured value is the default. A declared API's payload
  // schema may pin its own, because what has to stay inline for the payload to
  // validate is a property of the wire API, not of the deployment.
  if (request_protocol_ != LLMProtocol::Unspecified) {
    if (const PayloadSchema* payload_schema = AdapterRegistry::get(request_protocol_).schema();
        payload_schema != nullptr) {
      if (const std::optional<uint32_t> pinned =
              payload_schema->requestInlineStringThresholdBytes();
          pinned.has_value()) {
        return *pinned;
      }
    }
  }
  return config_->inlineStringThresholdBytes();
}

bool AiProtocolManagerFilter::feedParser(const Buffer::Instance& data, bool end_stream) {
  // Feed the frame's slices where they lie: the parser accepts a split at any
  // byte boundary, so there is no need to join them into one block. Copying here
  // would reintroduce the per-stream footprint the external buffer avoids.
  absl::Status status = absl::OkStatus();
  const Buffer::RawSliceVector slices = data.getRawSlices();
  for (size_t i = 0; i < slices.size() && status.ok(); ++i) {
    // Only the final slice of a terminal frame closes the document.
    const bool last_slice = (i + 1 == slices.size());
    status = request_parser_->feed(
        absl::string_view(static_cast<const char*>(slices[i].mem_), slices[i].len_),
        last_slice && end_stream);
  }
  if (status.ok() && end_stream && slices.empty()) {
    // getRawSlices() omits empty slices, so a terminal frame carrying no bytes
    // leaves the document open; close it here.
    status = request_parser_->feed("", /*end_stream=*/true);
  }

  if (!status.ok()) {
    if (request_mode_ == RequestMode::Strict) {
      config_->stats().request_parse_error_.inc();
      rejectInvalidPayload(status);
      return false;
    }
    // Best effort: the payload is forwarded as it stands, just without a
    // document for later filters to work from.
    config_->stats().request_passthrough_.inc();
    ENVOY_LOG(debug, "ai_protocol_manager: forwarding unparsed payload: {}", status.message());
    request_parser_.reset();
    return true;
  }

  if (end_stream) {
    request_json_ = request_parser_->takeDocument();
    request_parser_.reset();
    request_parsed_ = true;
    config_->stats().request_parsed_.inc();
  }
  return true;
}

void AiProtocolManagerFilter::rejectInvalidPayload(const absl::Status& status) {
  ENVOY_LOG(debug, "ai_protocol_manager: rejecting request: {}", status.message());
  payload_rejected_ = true;
  request_parser_.reset();
  if (decode_bridge_ != nullptr) {
    decode_bridge_->detachFromFilterChain();
  }
  decode_payload_reader_.reset();
  decoder_callbacks_->sendLocalReply(Http::Code::BadRequest, status.message(), nullptr,
                                     std::nullopt, "ai_protocol_manager_invalid_json");
}

Http::FilterDataStatus AiProtocolManagerFilter::decodeData(Buffer::Instance& data,
                                                           bool end_stream) {
  if (decodeRejected()) {
    // Already terminated by the local reply; drop whatever is still in flight.
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }
  if (decode_ingestion_buffer_manager_ == nullptr) {
    // decodeHeaders() decided this stream is none of our business.
    return Http::FilterDataStatus::Continue;
  }

  // The framing promised a body but no byte of one arrived -- a chunked request
  // whose only chunk is the terminator, or an empty terminal DATA frame. There
  // is no payload to validate or forward, so let the headers and terminal frame flow.
  if (end_stream && data.length() == 0 && decode_ingestion_buffer_manager_->empty()) {
    request_parser_.reset();
    return Http::FilterDataStatus::Continue;
  }

  if (request_parser_ != nullptr && !feedParser(data, end_stream)) {
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  decode_ingestion_buffer_manager_->onData(data, end_stream);
  if (end_stream) {
    finalizeDecode(/*has_trailers=*/false);
  }
  // Hold the chain here until the payload is forwarded into decode_chain_writer_.
  return Http::FilterDataStatus::StopIterationNoBuffer;
}

Http::FilterTrailersStatus AiProtocolManagerFilter::decodeTrailers(Http::RequestTrailerMap&) {
  if (decodeRejected()) {
    return Http::FilterTrailersStatus::StopIteration;
  }
  if (decode_ingestion_buffer_manager_ == nullptr) {
    return Http::FilterTrailersStatus::Continue;
  }
  // A trailer-only request (no body) has nothing to forward; let the trailers flow.
  if (decode_ingestion_buffer_manager_->empty()) {
    return Http::FilterTrailersStatus::Continue;
  }

  // No data frame carried end_stream, so the document is still open. Closing it
  // here is what catches a truncated payload.
  if (request_parser_ != nullptr) {
    Buffer::OwnedImpl empty;
    if (!feedParser(empty, /*end_stream=*/true)) {
      return Http::FilterTrailersStatus::StopIteration;
    }
  }

  finalizeDecode(/*has_trailers=*/true);
  // Hold the trailers behind the forwarded body until the completion callback
  // above releases them.
  return Http::FilterTrailersStatus::StopIteration;
}

void AiProtocolManagerFilter::finalizeDecode(bool has_trailers) {
  decode_ingestion_buffer_manager_->endStream();
  if (decodeRejected()) {
    // A synchronous ExternalBuffer::write() failure during the terminal onData() or endStream()
    // already sent the 500 local reply via DecoderFilterChainBridge::onUnrecoverableError().
    return;
  }
  decode_payload_reader_ =
      IngestionBufferManager::exportPayloadReader(std::move(decode_ingestion_buffer_manager_));
  auto on_complete = [this, has_trailers](absl::Status status) {
    if (decodeRejected()) {
      return;
    }
    if (!status.ok()) {
      ENVOY_LOG(error, "ai_protocol_manager: request pipeline failed: {}", status.message());
      if (isExternalBufferError(status) && decode_bridge_ != nullptr) {
        decode_payload_reader_.reset();
        decode_bridge_->notifyUnrecoverableError();
      } else {
        payload_rejected_ = true;
        if (decode_bridge_ != nullptr) {
          decode_bridge_->detachFromFilterChain();
        }
        decode_payload_reader_.reset();
        decoder_callbacks_->sendLocalReply(Http::Code::BadGateway, status.message(), nullptr,
                                           std::nullopt, "ai_protocol_manager_replay_error");
      }
      return;
    }
    if (has_trailers) {
      // Body fully forwarded; release the held trailers (they carry END_STREAM) so
      // they follow the body in order.
      decoder_callbacks_->continueDecoding();
    } else {
      // Terminate the stream with an empty end_stream data frame after the forwarded body.
      Buffer::OwnedImpl end_marker;
      decoder_callbacks_->injectDecodedDataToFilterChain(end_marker, /*end_stream=*/true);
    }
  };

  if (request_parsed_) {
    ASSERT(request_headers_ != nullptr);
    const AiFilterContext context{.stream_info = decoder_callbacks_->streamInfo(),
                                  .request_headers = *request_headers_,
                                  .request_protocol = request_protocol_,
                                  .request_payload_bytes = decode_payload_reader_->length(),
                                  .response_protocol = route_response_protocol_,
                                  .request_binding = request_binding_,
                                  .response_binding = route_response_binding_};
    std::vector<AiFilterSharedPtr> filters;
    filters.reserve(config_->aiFilterFactories().size());
    for (const AiFilterFactoryCb& factory : config_->aiFilterFactories()) {
      if (AiFilterSharedPtr filter = factory(context); filter != nullptr) {
        filters.push_back(std::move(filter));
      }
    }
    // The route and the chain are configured apart, so only a request shows that the chain
    // leaves a binding the route declares unapplied.
    const BindingUse applied = bindingsApplied(filters);
    const bool request_unused = route_request_binding_ != nullptr && !applied.request;
    const bool response_unused = route_response_binding_ != nullptr && !applied.response;
    if (request_unused || response_unused) {
      config_->stats().route_binding_unused_.inc();
      ENVOY_LOG(debug, "ai_protocol_manager: no AI filter applies the route's {} binding",
                request_unused && response_unused ? "request and response"
                : request_unused                  ? "request"
                                                  : "response");
    }
    // TODO(penguingao): Avoid always passing downstream StreamInfo when constructing
    // FilterManager; when AI Protocol Manager is placed in an upstream filter chain, it should
    // behave differently.
    filter_manager_ = std::make_unique<FilterManager>(std::move(filters));
    filter_manager_->startRequest(
        std::move(request_json_), decode_chain_writer_.get(), decode_payload_reader_.get(),
        decoder_callbacks_->dispatcher(), decoder_callbacks_->streamInfo(), std::move(on_complete),
        request_headers_,
        [this](Http::Code code, std::string details) {
          if (decodeRejected()) {
            return;
          }
          ENVOY_LOG(debug, "ai_protocol_manager: rejecting request via local reply: {} {}",
                    static_cast<uint32_t>(code), details);
          payload_rejected_ = true;
          if (decode_bridge_ != nullptr) {
            decode_bridge_->detachFromFilterChain();
          }
          decode_payload_reader_.reset();
          decoder_callbacks_->sendLocalReply(code, details, nullptr, std::nullopt,
                                             "ai_protocol_manager_filter_rejected");
        },
        config_->alwaysSerializeRequest(), request_protocol_,
        clientPathMatcher(request_headers_->getPathValue(), request_binding_));
  } else {
    auto executor =
        std::make_shared<Coroutine::DispatcherExecutor>(decoder_callbacks_->dispatcher());
    auto completed = std::make_shared<bool>(false);
    Coroutine::DetachedHandle handle = Coroutine::launch(
        streamPayload(*decode_payload_reader_, 0, decode_payload_reader_->length(),
                      *decode_chain_writer_),
        std::move(executor),
        [completed, on_complete = std::move(on_complete)](absl::Status status) mutable {
          *completed = true;
          on_complete(std::move(status));
        },
        Coroutine::StartMode::Inline);
    if (!*completed) {
      passthrough_handle_ = std::move(handle);
    }
  }
}

Http::FilterHeadersStatus AiProtocolManagerFilter::encodeHeaders(Http::ResponseHeaderMap& headers,
                                                                 bool end_stream) {
  if (config_ == nullptr) {
    return Http::FilterHeadersStatus::Continue;
  }

  // Route scoping: only declared AI endpoints are inspected unless the filter
  // opted into unconfigured routes, so enabling token usage on a mixed
  // listener does not silently parse unrelated JSON/SSE responses. Resolved
  // fresh here rather than cached from the decode path: the decode-path copy
  // is not taken when request handling is disabled, and it could be stale --
  // a later decode filter may refresh the route (clearRouteCache), and by
  // response time the route is frozen as the one that actually routed the
  // request.
  const RouteConfig* route_config =
      Http::Utility::resolveMostSpecificPerFilterConfig<RouteConfig>(encoder_callbacks_);
  // The route is not the only thing that declares an AI endpoint: a filter
  // ahead can name the client's API in `envoy.ai.llm_protocol.request` filter
  // state, and the decode path treats such a request as an AI endpoint with or
  // without a route entry. The encode path has to agree, or a response whose
  // request was parsed, filtered and transcoded as AI traffic would be skipped
  // for token usage merely because the route itself says nothing -- the gap
  // `include_unconfigured_routes` exists to opt into deliberately, not to fall
  // into. Read fresh here for the same reason the route is.
  const StreamInfo::FilterState& filter_state = *encoder_callbacks_->streamInfo().filterState();
  const LLMProtocol filter_state_request_api = RequestLlmProtocol::fromFilterState(filter_state);
  const bool want_token_usage =
      config_->tokenUsageEnabled() &&
      (route_config != nullptr || filter_state_request_api != LLMProtocol::Unspecified ||
       config_->includeUnconfiguredRoutes());
  // A response runs the AI filters when its request was a strict AI call (a named endpoint, or
  // one whose API a filter named/detected) and at least one filter in the chain handles responses.
  const bool can_filter_response = filter_manager_ != nullptr &&
                                   filter_manager_->hasResponseFilters() && !decodeRejected() &&
                                   (request_mode_ == RequestMode::Strict ||
                                    filter_state_request_api != LLMProtocol::Unspecified);

  if (!can_filter_response && !want_token_usage) {
    return Http::FilterHeadersStatus::Continue;
  }

  // Only successful responses carry usage or run response filters; errors and
  // local replies pass through uninspected.
  const auto status = Http::Utility::getResponseStatusOrNullopt(headers);
  if (!status.has_value() || status.value() < 200 || status.value() >= 300) {
    return Http::FilterHeadersStatus::Continue;
  }

  // Content-type selection first: only responses that would otherwise be
  // inspected can count an encoding skip.
  const absl::string_view content_type = headers.getContentTypeValue();
  const bool is_sse = contentTypeMatches(content_type, SseContentType);
  const bool is_json = !is_sse && isJsonResponse(headers, end_stream);
  if (!is_sse && !is_json) {
    return Http::FilterHeadersStatus::Continue;
  }

  // A compressed body cannot be inspected here: unless the body is decompressed
  // before this filter on the encode path, extraction is skipped (the response
  // is unaffected either way).
  if (!contentEncodingIsIdentity(headers)) {
    if (want_token_usage) {
      config_->stats().unsupported_content_encoding_.inc();
    }
    return Http::FilterHeadersStatus::Continue;
  }

  // An eligible headers-only response carries no usage: counted like an
  // empty terminal body, independent of codec framing.
  if (end_stream) {
    if (want_token_usage) {
      config_->stats().token_usage_missing_.inc();
    }
    return Http::FilterHeadersStatus::Continue;
  }

  uint64_t content_length = 0;
  const bool has_content_length =
      absl::SimpleAtoi(headers.getContentLengthValue(), &content_length);

  if (can_filter_response && (is_sse || is_json)) {
    headers.removeContentLength();
    encode_bridge_ = std::make_unique<EncoderFilterChainBridge>(
        *encoder_callbacks_, *decoder_callbacks_, config_->stats());
    encode_chain_writer_ = std::make_unique<ChainWriter>(*encode_bridge_);
    if (is_sse) {
      filter_manager_->startSseResponse(
          config_->bufferFactory(), *encode_bridge_, *encode_chain_writer_,
          [this](absl::Status status) { onEncodeComplete(std::move(status)); });
    } else if (is_json) {
      filter_manager_->startUnaryResponse(
          config_->bufferFactory(), *encode_bridge_, *encode_chain_writer_,
          [this](absl::Status status) { onEncodeComplete(std::move(status)); });
    }
  }

  if (want_token_usage) {
    // The wire API to extract against, in precedence order: the backend API a filter left in
    // filter state, the route's declared response API, the request API in effect (the one a
    // filter left in filter state, else the route's declared one), the configured fallback;
    // Unspecified auto-detects from the response shape. The backend API is resolved through the
    // same rule the transcoder follows, so the two cannot disagree about the backend. The request
    // API stands in for an undeclared backend one on the assumption that, absent any word of
    // translation, the backend speaks what the client does -- which is also what lets an
    // endpoint declared from filter state alone extract as its named API rather than by guess.
    LLMProtocol protocol = config_->defaultLLMProtocol();
    if (filter_state_request_api != LLMProtocol::Unspecified) {
      protocol = filter_state_request_api;
    } else if (route_config != nullptr &&
               route_config->requestProtocol() != LLMProtocol::Unspecified) {
      protocol = route_config->requestProtocol();
    }
    if (route_config != nullptr && route_config->responseProtocol() != LLMProtocol::Unspecified) {
      protocol = route_config->responseProtocol();
    }
    protocol = ResponseLlmProtocol::resolve(filter_state, protocol);

    // Observation buffers charge the stream's memory account when tracking is
    // enabled; in an upstream installation the decoder callbacks resolve to the
    // downstream stream's account.
    const Buffer::BufferMemoryAccountSharedPtr account = decoder_callbacks_->account();
    if (is_sse) {
      response_handler_ = std::make_unique<SseResponseHandler>(protocol, config_->maxSseEventSize(),
                                                               config_->maxParsedSseEvents(),
                                                               config_->stats(), account);
    } else {
      auto handler = std::make_unique<JsonResponseHandler>(protocol, config_->maxJsonBodySize(),
                                                           config_->stats(), account);
      // A body already known (from content-length) to exceed the cap abandons
      // extraction up front, through the same transition the incremental cap
      // takes -- identical bodies produce the identical outcome regardless of
      // whether the length was advertised. onData() stays authoritative for
      // absent or wrong lengths.
      if (has_content_length && content_length > config_->maxJsonBodySize()) {
        handler->abandonOverLimit();
      }
      response_handler_ = std::move(handler);
    }
  }
  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus AiProtocolManagerFilter::encodeData(Buffer::Instance& data,
                                                           bool end_stream) {
  if (response_handler_ != nullptr && !response_finalized_) {
    response_handler_->onData(data);
    if (end_stream) {
      response_handler_->onEndStream();
      if (finalizeResponseHandling() && config_->synthesizeUsageTrailers()) {
        // Synthesize empty trailers at end of stream to wake trailer-driven consumers.
        encoder_callbacks_->addEncodedTrailers();
        config_->stats().usage_trailers_synthesized_.inc();
        encode_has_trailers_ = true;
        ENVOY_LOG(trace, "ai_protocol_manager: added end-of-stream trailers to carry usage");
      }
    }
  }

  if (encode_chain_writer_ != nullptr) {
    if (encodeRejected()) {
      data.drain(data.length());
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    if (end_stream) {
      encode_input_ended_ = true;
    }
    filter_manager_->onResponseData(data, end_stream);
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus AiProtocolManagerFilter::encodeTrailers(Http::ResponseTrailerMap&) {
  if (response_handler_ != nullptr && !response_finalized_) {
    // Trailers end the body: the handler must observe end-of-stream (parsing a
    // buffered JSON body, resolving a pending SSE terminator) before the
    // result is finalized.
    response_handler_->onEndStream();
    finalizeResponseHandling();
  }

  if (encode_chain_writer_ != nullptr) {
    if (encodeRejected()) {
      return Http::FilterTrailersStatus::StopIteration;
    }
    encode_has_trailers_ = true;
    if (!encode_input_ended_) {
      encode_input_ended_ = true;
      Buffer::OwnedImpl empty;
      filter_manager_->onResponseData(empty, /*end_stream=*/true);
    }
    return Http::FilterTrailersStatus::StopIteration;
  }

  return Http::FilterTrailersStatus::Continue;
}

void AiProtocolManagerFilter::onEncodeComplete(absl::Status status) {
  if (encodeRejected()) {
    return;
  }
  if (!status.ok()) {
    ENVOY_LOG(error, "ai_protocol_manager: response filter chain failed: {}", status.message());
    if (isExternalBufferError(status) && encode_bridge_ != nullptr) {
      encode_bridge_->notifyUnrecoverableError();
    } else {
      encode_rejected_ = true;
      if (encode_bridge_ != nullptr) {
        encode_bridge_->detachFromFilterChain();
      }
      encoder_callbacks_->sendLocalReply(Http::Code::BadGateway, status.message(), nullptr,
                                         std::nullopt, "ai_protocol_manager_response_error");
    }
    return;
  }
  if (encode_has_trailers_) {
    encoder_callbacks_->continueEncoding();
  } else {
    Buffer::OwnedImpl end_marker;
    encoder_callbacks_->injectEncodedDataToFilterChain(end_marker, /*end_stream=*/true);
  }
}

bool AiProtocolManagerFilter::finalizeResponseHandling() {
  response_finalized_ = true;

  TokenUsage usage = response_handler_->usage();
  finalizeUsage(usage);
  const bool degraded = response_handler_->degraded() || usage.canonicalizationOverflow();
  if (!usage.hasAny() && !degraded) {
    // Legitimately absent usage: e.g. an OpenAI stream without
    // `stream_options.include_usage`, or an unrecognized response shape.
    config_->stats().token_usage_missing_.inc();
    return false;
  }

  // Two publications for one stream (both-placement installs) would leave
  // consumers with an ambiguous record. First writer wins: the upstream
  // instance publishes first, later instances skip.
  const auto& existing_metadata =
      encoder_callbacks_->streamInfo().dynamicMetadata().typed_filter_metadata();
  if (existing_metadata.contains(config_->metadataNamespace())) {
    ENVOY_LOG(debug,
              "ai_protocol_manager: namespace {} already published for this stream "
              "(both-placement installation); skipping duplicate publication",
              config_->metadataNamespace());
    config_->stats().token_usage_duplicate_.inc();
    return false;
  }

  // Convert the finalized accumulator once into the authoritative typed
  // record (envoy.data.ai.v3.TokenUsage). When extraction failed outright the
  // record is status-only (llm_protocol/model/extraction_status, no counts),
  // letting consumers distinguish "failed to extract" from "no usage
  // supplied". Only typed metadata is published: consumers with full-fidelity
  // needs (ext_proc typed forwarding, filters reading typed metadata) share
  // the proto definition; no untyped Struct mirror is emitted.
  // TODO(botengyao): move this dynamic-metadata publication into a built-in
  // AI payload filter once the payload filter manager (the in-filter chain
  // over the parsed payload) lands. The filter core then only orchestrates
  // transport, and publication becomes an ordered, configurable chain entry
  // like any other payload feature.
  const envoy::data::ai::v3::TokenUsage typed = typedUsage(usage, degraded);
  // In both roles streamInfo() resolves to the downstream request's
  // StreamInfo. Under retries/hedging only the router-selected attempt
  // streams to a clean end of stream, so only the winner reaches this write.
  Protobuf::Any typed_any;
  MessageUtil::packFrom(typed_any, typed);
  encoder_callbacks_->streamInfo().setDynamicTypedMetadata(config_->metadataNamespace(), typed_any);

  if (!usage.hasAny()) {
    config_->stats().token_usage_failed_.inc();
    ENVOY_LOG(trace, "ai_protocol_manager: status-only (failed) record published to namespace {}",
              config_->metadataNamespace());
    return true;
  }
  if (degraded) {
    config_->stats().token_usage_partial_.inc();
  }
  if (usage.provider_total_tokens.has_value() && usage.total_tokens.has_value() &&
      usage.provider_total_tokens.value() != usage.total_tokens.value()) {
    config_->stats().token_usage_total_mismatch_.inc();
  }
  config_->stats().token_usage_found_.inc();
  ENVOY_LOG(trace, "ai_protocol_manager: token usage published to namespace {}",
            config_->metadataNamespace());
  return true;
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
