#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/extensions/filters/http/ai_protocol_manager/v3/ai_protocol_manager.pb.h"
#include "envoy/router/router.h"
#include "envoy/server/factory_context.h"
#include "envoy/stats/scope.h"

#include "source/common/common/logger.h"
#include "source/common/coroutine/launch.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/chain_writer.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/ingestion_buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf_parser.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_binding.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_protocol_conversion.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"
#include "source/extensions/filters/http/ai_protocol_manager/response_handler.h"
#include "source/extensions/filters/http/ai_protocol_manager/stats.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

using PerRouteProto =
    envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManagerPerRoute;

class FilterConfig;
using FilterConfigSharedPtr = std::shared_ptr<const FilterConfig>;

class FilterConfig {
public:
  FilterConfig(
      const envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager& proto,
      Stats::Scope& scope, AiFilterFactories ai_filter_factories,
      ExternalBufferFactorySharedPtr buffer_factory);

  static absl::StatusOr<FilterConfigSharedPtr>
  create(const envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager& proto,
         Server::Configuration::ServerFactoryContext& context, Stats::Scope& scope,
         ExternalBufferFactorySharedPtr buffer_factory);

  bool requestHandlingEnabled() const { return request_handling_enabled_; }
  const AiFilterFactories& aiFilterFactories() const { return ai_filter_factories_; }
  bool parseUnconfiguredRoutes() const { return parse_unconfigured_routes_; }
  bool alwaysSerializeRequest() const { return always_serialize_request_; }
  uint32_t inlineStringThresholdBytes() const { return inline_string_threshold_bytes_; }
  std::optional<uint32_t> maxInMemoryBytes() const { return max_in_memory_bytes_; }
  bool tokenUsageEnabled() const { return token_usage_enabled_; }
  bool includeUnconfiguredRoutes() const { return include_unconfigured_routes_; }
  LLMProtocol defaultLLMProtocol() const { return default_llm_protocol_; }
  const std::string& metadataNamespace() const { return metadata_namespace_; }
  bool synthesizeUsageTrailers() const { return synthesize_usage_trailers_; }
  uint32_t maxSseEventSize() const { return max_sse_event_size_; }
  uint32_t maxJsonBodySize() const { return max_json_body_size_; }
  uint32_t maxParsedSseEvents() const { return max_parsed_sse_events_; }
  AiProtocolManagerStats& stats() const { return stats_; }
  ExternalBufferFactory& bufferFactory() const { return *buffer_factory_; }

private:
  // Counters are thread-safe to increment; mutable so a shared const config
  // serves them.
  mutable AiProtocolManagerStats stats_;
  const bool request_handling_enabled_ = false;
  const bool parse_unconfigured_routes_ = false;
  const bool always_serialize_request_ = true;
  const uint32_t inline_string_threshold_bytes_ = 0;
  const std::optional<uint32_t> max_in_memory_bytes_;
  const bool token_usage_enabled_ = false;
  const bool include_unconfigured_routes_ = false;
  const LLMProtocol default_llm_protocol_ = LLMProtocol::Unspecified;
  const std::string metadata_namespace_;
  const bool synthesize_usage_trailers_ = false;
  const uint32_t max_sse_event_size_ = 0;
  const uint32_t max_json_body_size_ = 0;
  const uint32_t max_parsed_sse_events_ = 0;
  const AiFilterFactories ai_filter_factories_;
  const ExternalBufferFactorySharedPtr buffer_factory_;
};

// Per-route configuration. Its presence declares the route an AI endpoint.
// The request and response wire APIs are declared separately (protocol
// translation can make them differ); either may be Unspecified when the
// route left it undeclared.
class RouteConfig : public Router::RouteSpecificFilterConfig {
public:
  // Fails on a binding that does not parse, or one on a side that names no API.
  static absl::StatusOr<std::unique_ptr<RouteConfig>> create(const PerRouteProto& proto);

  // Whether the route opts its unframed HTTP JSON request payloads into filter
  // inspection (strictly when an API is named, best-effort otherwise).
  bool hasRequest() const { return has_request_; }
  LLMProtocol requestProtocol() const { return request_protocol_; }
  LLMProtocol responseProtocol() const { return response_protocol_; }
  // How the route's clients, and its backend, carry their APIs on HTTP; null
  // when the route names none.
  const LlmBindingConstSharedPtr& requestBinding() const { return request_binding_; }
  const LlmBindingConstSharedPtr& responseBinding() const { return response_binding_; }

  // The wire API for response extraction on this route: the declared response
  // API, falling back to the declared request API.
  LLMProtocol effectiveResponseProtocol() const {
    return response_protocol_ != LLMProtocol::Unspecified ? response_protocol_ : request_protocol_;
  }

private:
  RouteConfig(const PerRouteProto& proto, LlmBindingConstSharedPtr&& request_binding,
              LlmBindingConstSharedPtr&& response_binding)
      : has_request_(proto.has_request()),
        request_protocol_(protocolFromProto(proto.request().llm_protocol())),
        response_protocol_(protocolFromProto(proto.response().llm_protocol())),
        request_binding_(std::move(request_binding)),
        response_binding_(std::move(response_binding)) {}

  const bool has_request_ = false;
  const LLMProtocol request_protocol_ = LLMProtocol::Unspecified;
  const LLMProtocol response_protocol_ = LLMProtocol::Unspecified;
  const LlmBindingConstSharedPtr request_binding_;
  const LlmBindingConstSharedPtr response_binding_;
};

// AI Protocol Manager HTTP filter (alpha).
//
// The filter manages AI endpoint traffic: it holds a request payload and
// parses it against the wire API the endpoint declares -- which is what lets
// routing, admission and policy act on a payload the proxy understands rather
// than on opaque bytes.
//
// As the body arrives the filter offloads it into an ExternalBuffer -- keeping
// a large payload out of the connection manager's buffers -- and parses and
// validates the JSON in a streaming fashion alongside. The chain is held
// meanwhile: decodeHeaders() stops iteration when a body follows, and the
// headers stay pinned here while decodeData() keeps offloading. Only once the
// payload is validated does the filter replay the buffered body back into the
// chain; the first injectDecodedDataToFilterChain() call releases the held
// headers ahead of it, so subsequent filters see the headers immediately
// followed by the payload. An invalid payload is rejected rather than
// forwarded.
//
// None of that happens for a stream the filter has no reason to inspect:
// decodeHeaders() returns Continue and the offload path is never entered.
//
// Payload ingestion, reading, and filter-chain emission are split across
// IngestionBufferManager (ingestion_buffer_manager.h), PayloadReader
// (payload_reader.h), and ChainWriter (chain_writer.h), coordinated through the
// path-specific FilterChainBridge (filter_chain_bridge.h).
//
// Parsing runs alongside the offload: every body frame is fed to a
// JsonWithExtBufParser before it reaches the IngestionBufferManager, so the two
// see the identical byte stream from the first body byte -- which is what makes
// the parser's recorded offsets valid buffer offsets (json_with_ext_buf_parser.h).
// Feeding first also fails a malformed payload the moment the bad byte arrives,
// not after the whole upload.
//
// Request processing only holds unencoded, unframed HTTP JSON payloads
// (`application/json` or a `+json` suffix, excluding gRPC, gRPC-Web, Connect
// streaming, `application/stream+json`, upgrades, CONNECT, and non-identity
// `Content-Encoding`); all other requests pass through untouched on every
// route. Eligible JSON requests run in one of three modes (RequestMode):
// - Strict: a route naming a wire API (`request.llm_protocol`) or a filter
//   ahead naming `envoy.ai.llm_protocol.request` in filter state. Malformed
//   JSON is rejected with a 400 so Envoy and the backend cannot read the same
//   body differently.
// - BestEffort: an unnamed per-route `request {}` (`LLM_PROTOCOL_UNSPECIFIED`)
//   with no API in filter state, or an unconfigured route when
//   `parse_unconfigured_routes` is enabled. Malformed JSON is forwarded
//   unchanged.
// - Skip: everything else passes through untouched.
//
// At end of payload the configured AI filters run over the parsed document
// (filter_manager.h); payload schema validation is one of them. Normalization
// comes later.
//
// Encode (response) path: observe-only token-usage extraction. When
// response_handling.token_usage is configured, 2xx SSE/JSON responses on
// configured routes (or on all routes with include_unconfigured_routes) are
// teed into a ResponseHandler; at end of stream the normalized usage is
// published as dynamic metadata on the downstream StreamInfo, from downstream
// and upstream installations alike. Without an active encode_chain_writer_, the
// filter never stops iteration or mutates the response; extraction works on
// bounded side state, synchronously on the encode callbacks, and no handler
// failure can affect the stream.
class AiProtocolManagerFilter : public Http::PassThroughFilter,
                                public Logger::Loggable<Logger::Id::filter> {
public:
  explicit AiProtocolManagerFilter(FilterConfigSharedPtr config) : config_(std::move(config)) {}

  // Http::StreamFilterBase
  void onDestroy() override;

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;

  // Http::StreamEncoderFilter
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override;

private:
  // How decodeHeaders() classified this stream's request payload.
  enum class RequestMode {
    Skip,       // Pass through untouched.
    BestEffort, // Hold JSON only; malformed JSON fails open; responses run AI filters only if
                // an AI filter detects an API.
    Strict,     // Hold and validate strictly; malformed JSON -> 400; responses run AI filters
                // when any filter in the chain handles responses.
  };

  // Feeds one body frame to the parser in place. Returns false only if the
  // payload was rejected, in which case the caller must not offload or replay
  // it; a best-effort parse that fails abandons parsing and returns true.
  bool feedParser(const Buffer::Instance& data, bool end_stream);

  // Terminates the stream with a 400 for a payload that failed to parse.
  void rejectInvalidPayload(const absl::Status& status);

  // The inline-string threshold for this stream: the declared API's payload
  // schema when it pins one, otherwise the filter's configured default.
  uint32_t inlineStringThresholdBytes() const;

  // Publish the accumulated token usage as dynamic metadata and account stats.
  // Called exactly once, at response end of stream (data or trailers).
  // Returns whether a record was published for this stream.
  bool finalizeResponseHandling();

  // Finalizes the decode path when the full request body (and optional trailers) has been received.
  // Sets endStream on `decode_ingestion_buffer_manager_` and executes the AI filter chain or
  // forwards the body.
  void finalizeDecode(bool has_trailers);

  // Invoked when the SSE response filter pipeline completes or fails.
  void onEncodeComplete(absl::Status status);

  bool decodeRejected() const {
    return payload_rejected_ ||
           (decode_bridge_ != nullptr &&
            (decode_bridge_->detached() || decode_bridge_->hasUnrecoverableError()));
  }

  bool encodeRejected() const {
    return encode_rejected_ ||
           (encode_bridge_ != nullptr &&
            (encode_bridge_->detached() || encode_bridge_->hasUnrecoverableError()));
  }

  FilterConfigSharedPtr config_;

  // Declared before `decode_ingestion_buffer_manager_`, `decode_chain_writer_`,
  // `encode_chain_writer_`, and `filter_manager_` so the bridges outlive the ingest managers,
  // writers, and coroutines that reference them.
  FilterChainBridgePtr decode_bridge_;

  // Created when decodeHeaders() decides to inspect this stream and moved into
  // IngestionBufferManager::exportPayloadReader() during finalizeDecode(). Outlives
  // request_parser_, which is released as soon as parsing is done with.
  IngestionBufferManagerPtr decode_ingestion_buffer_manager_;
  PayloadReaderSharedPtr decode_payload_reader_;
  // Injects request body chunks back into the HTTP decode filter chain via `decode_bridge_`.
  ChainWriterPtr decode_chain_writer_;
  std::optional<Coroutine::DetachedHandle> passthrough_handle_;

  FilterChainBridgePtr encode_bridge_;
  // Injects response body chunks back into the HTTP encode filter chain via `encode_bridge_`.
  ChainWriterPtr encode_chain_writer_;

  // Copied out of the route configuration rather than held by pointer: the route
  // can be re-resolved mid-stream, which would leave a cached pointer dangling,
  // and these are scalars or shared.
  RequestMode request_mode_{RequestMode::Skip};
  LLMProtocol request_protocol_{LLMProtocol::Unspecified};
  LLMProtocol route_response_protocol_{LLMProtocol::Unspecified};
  LlmBindingConstSharedPtr route_request_binding_;
  LlmBindingConstSharedPtr request_binding_;
  LlmBindingConstSharedPtr route_response_binding_;

  JsonWithExtBuf request_json_;
  // Whether request_json_ holds the whole payload, for the AI filters to run over.
  bool request_parsed_{false};
  // Cleared once parsing is done with, whether it completed, was abandoned, or
  // failed the request.
  std::unique_ptr<JsonWithExtBufParser> request_parser_;

  // Once set, later frames on the dying stream are dropped, not offloaded.
  bool payload_rejected_{false};

  // Request headers for this stream. Held by pointer during decode path.
  Http::RequestHeaderMap* request_headers_{nullptr};

  // FilterManager orchestrating the AI filter chain.
  std::unique_ptr<FilterManager> filter_manager_;

  // Encode-path state.
  ResponseHandlerPtr response_handler_;
  bool response_finalized_{false};
  bool encode_input_ended_{false};
  bool encode_has_trailers_{false};
  bool encode_rejected_{false};
};

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
