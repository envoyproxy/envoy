#include "source/extensions/http/ai_filters/transcoder/filter.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "source/common/coroutine/status_macros.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace Transcoder {

using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::AiRequest;
using HttpFilters::AiProtocolManager::AiRequestPropagator;
using HttpFilters::AiProtocolManager::AiRequestPtr;
using HttpFilters::AiProtocolManager::AiRequestReceiver;
using HttpFilters::AiProtocolManager::AiResponseStreamPropagator;
using HttpFilters::AiProtocolManager::AiResponseStreamReceiver;
using HttpFilters::AiProtocolManager::BindingUse;
using HttpFilters::AiProtocolManager::FieldPathSegment;
using HttpFilters::AiProtocolManager::FlattenJsonField;
using HttpFilters::AiProtocolManager::HeaderMutation;
using HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr;
using HttpFilters::AiProtocolManager::LlmBindingMatch;
using HttpFilters::AiProtocolManager::LlmBindingObject;
using HttpFilters::AiProtocolManager::LlmBindingRead;
using HttpFilters::AiProtocolManager::LlmBindingReadObject;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::LocalReplier;
using HttpFilters::AiProtocolManager::PayloadKind;
using HttpFilters::AiProtocolManager::RequestLlmProtocol;
using HttpFilters::AiProtocolManager::ResponseLlmProtocol;
using HttpFilters::AiProtocolManager::SseEventPtr;
using HttpFilters::AiProtocolManager::SseStreamPropagator;
using HttpFilters::AiProtocolManager::SseStreamReceiver;
using HttpFilters::AiProtocolManager::stringFromFilterState;
using HttpFilters::AiProtocolManager::TranscodeContext;
using HttpFilters::AiProtocolManager::TranscodeDirection;
using HttpFilters::AiProtocolManager::TranscodeLeg;
using HttpFilters::AiProtocolManager::TranscodeStreamState;
using HttpFilters::AiProtocolManager::TranscodingEngine;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using TranscoderProto = envoy::extensions::http::ai_filters::transcoder::v3::Transcoder;

namespace {

void flattenInto(const nlohmann::json& node, std::vector<FieldPathSegment>& path,
                 std::vector<FlattenJsonField>& out) {
  if (node.is_object() && !node.empty()) {
    for (const auto& [key, value] : node.items()) {
      path.emplace_back(key);
      flattenInto(value, path, out);
      path.pop_back();
    }
    return;
  }
  if (node.is_array() && !node.empty()) {
    for (size_t i = 0; i < node.size(); ++i) {
      path.emplace_back(i);
      flattenInto(node[i], path, out);
      path.pop_back();
    }
    return;
  }
  out.emplace_back(path, node);
}

} // namespace

nlohmann::json unflattenFields(absl::Span<const FlattenJsonField> fields) {
  nlohmann::json root = nlohmann::json::object();
  // Whether the field before was a partial chunk of a string, which the next field completes.
  bool continues_string = false;
  for (const FlattenJsonField& field : fields) {
    nlohmann::json* curr = &root;
    for (const FieldPathSegment& seg : field.field_path()) {
      if (absl::holds_alternative<std::string>(seg)) {
        if (!curr->is_object()) {
          *curr = nlohmann::json::object();
        }
        curr = &((*curr)[absl::get<std::string>(seg)]);
      } else {
        const size_t idx = absl::get<size_t>(seg);
        if (!curr->is_array()) {
          *curr = nlohmann::json::array();
        }
        while (curr->size() <= idx) {
          curr->push_back(nullptr);
        }
        curr = &((*curr)[idx]);
      }
    }
    if (continues_string && curr->is_string() && field.node().is_string()) {
      curr->get_ref<std::string&>().append(field.node().get_ref<const std::string&>());
    } else {
      *curr = field.node();
    }
    continues_string = field.is_partial();
  }
  return root;
}

std::vector<FlattenJsonField> flattenJson(const nlohmann::json& json) {
  std::vector<FlattenJsonField> out;
  std::vector<FieldPathSegment> path;
  flattenInto(json, path, out);
  return out;
}

TranscoderFilterConfig::TranscoderFilterConfig(const TranscoderProto& proto,
                                               TranscodingEngine engine, Stats::Scope& scope)
    : stats_(TranscoderFilterStats{ALL_TRANSCODER_FILTER_STATS(
          POOL_COUNTER_PREFIX(scope, "ai_protocol_manager.transcoder."))}),
      request_handling_(proto.request_handling()), response_handling_(proto.response_handling()),
      engine_(std::move(engine)) {}

TranscoderFilter::TranscoderFilter(TranscoderFilterConfigSharedPtr config,
                                   const AiFilterContext& context)
    : config_(std::move(config)), source_protocol_(context.request_protocol),
      target_protocol_(context.response_protocol), request_headers_(context.request_headers),
      filter_state_(context.stream_info.filterState()), request_binding_(context.request_binding),
      route_response_binding_(context.response_binding),
      created_(std::chrono::duration_cast<std::chrono::seconds>(
                   context.stream_info.startTime().time_since_epoch())
                   .count()) {}

Coroutine::Task<absl::Status> TranscoderFilter::decode(AiRequestReceiver receive_request,
                                                       AiRequestPropagator propagate_request,
                                                       LocalReplier reply_locally) {
  ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());

  // Read even when this instance transcodes no request: the backend's dialect the instructions
  // name is the one its response legs convert from.
  absl::StatusOr<Instructions> instructions = readInstructions();
  if (!instructions.ok()) {
    // An instruction that cannot be followed is the proxy's configuration at fault, not the
    // client's request.
    ENVOY_LOG(debug, "transcoder: rejecting request: {}", instructions.status().message());
    std::move(reply_locally)(Http::Code::InternalServerError,
                             std::string(instructions.status().message()));
    co_return absl::OkStatus();
  }

  if (config_->requestHandling() == TranscoderProto::DIRECTION_UNSPECIFIED) {
    request_model_ = modelFromPath(*request);
    co_return co_await std::move(propagate_request)(std::move(request));
  }

  bool unresolved = false;
  const absl::Status status = transcodeRequest(*request, *instructions, unresolved);
  if (!status.ok()) {
    // A partially transcoded payload must never reach the next filter or the upstream: the rules
    // mutate the document in place, so a mid-rule failure leaves a document that is neither the
    // source shape nor the target shape. Failing the request is the only safe outcome. Unlike the
    // response path there is nothing on the wire yet, so a local reply is a clean failure.
    ENVOY_LOG(debug, "transcoder: rejecting request: {}", status.message());
    std::move(reply_locally)(unresolved ? Http::Code::InternalServerError : Http::Code::BadRequest,
                             std::string(status.message()));
    co_return absl::OkStatus();
  }

  config_->stats().transcoded_.inc();
  co_return co_await std::move(propagate_request)(std::move(request));
}

Coroutine::Task<absl::Status>
TranscoderFilter::encodeUnary(AiResponseStreamReceiver receive_response,
                              AiResponseStreamPropagator propagate_response) {
  const std::optional<TranscodeLeg> leg = responseLeg(PayloadKind::Response);
  if (!leg.has_value()) {
    co_return absl::OkStatus();
  }

  std::vector<FlattenJsonField> all_fields;
  while (true) {
    ASSIGN_OR_CO_RETURN(std::vector<FlattenJsonField> batch, co_await receive_response());
    if (batch.empty()) {
      break;
    }
    all_fields.insert(all_fields.end(), std::make_move_iterator(batch.begin()),
                      std::make_move_iterator(batch.end()));
  }

  if (all_fields.empty()) {
    co_return absl::OkStatus();
  }

  nlohmann::json doc = unflattenFields(all_fields);
  TranscodeContext ctx = responseContext();
  const absl::Status status = config_->engine().transcode(*leg, ctx, doc);
  if (!status.ok()) {
    config_->stats().failed_.inc();
    ENVOY_LOG(debug, "transcoder: forwarding unary response untranslated: {}", status.message());
    CO_RETURN_IF_ERROR(co_await propagate_response(std::move(all_fields)));
    co_return absl::OkStatus();
  }

  config_->stats().transcoded_.inc();
  CO_RETURN_IF_ERROR(co_await propagate_response(flattenJson(doc)));
  co_return absl::OkStatus();
}

Coroutine::Task<absl::Status> TranscoderFilter::encodeSSE(SseStreamReceiver receive_sse,
                                                          SseStreamPropagator propagate_sse) {
  const std::optional<TranscodeLeg> leg = responseLeg(PayloadKind::StreamEvent);
  if (!leg.has_value()) {
    co_return absl::OkStatus();
  }

  // The stream's memory lives exactly as long as the stream: this coroutine.
  TranscodeStreamState stream_state;
  TranscodeContext ctx = responseContext();
  ctx.stream_state = &stream_state;
  const TranscodingEngine& engine = config_->engine();

  while (true) {
    ASSIGN_OR_CO_RETURN(std::optional<SseEventPtr> event_opt, co_await receive_sse());
    if (!event_opt.has_value()) {
      break;
    }

    SseEventPtr event = std::move(*event_opt);
    absl::StatusOr<std::vector<SseEventPtr>> transcoded =
        engine.transcodeStreamEvent(*leg, ctx, event);
    if (!transcoded.ok()) {
      // The engine leaves a refused event untouched, so it can still go out as it came in.
      // TODO(ginama): forwarding the source payload breaks the contract of the filters after this
      // one, which expect the target's schema; the unary fallback in encodeUnary() does the same.
      // Failing the response instead needs error translation first: this fallback also carries
      // provider errors inside a 2xx (e.g. Gemini's in-stream 429 frame, Anthropic's `error`
      // event), which would otherwise become a generic 502. Fix both with one dialect-agnostic
      // policy for payloads the rules do not recognize.
      config_->stats().failed_.inc();
      ENVOY_LOG(debug, "transcoder: forwarding SSE frame untranslated: {}",
                transcoded.status().message());
      CO_RETURN_IF_ERROR(co_await propagate_sse(std::move(event)));
      continue;
    }
    if (transcoded->empty()) {
      continue;
    }
    config_->stats().transcoded_.inc();
    for (SseEventPtr& out : *transcoded) {
      CO_RETURN_IF_ERROR(co_await propagate_sse(std::move(out)));
    }
  }

  absl::StatusOr<std::vector<SseEventPtr>> trailer = engine.finishStream(*leg, ctx);
  if (!trailer.ok()) {
    config_->stats().failed_.inc();
    ENVOY_LOG(debug, "transcoder: cannot end the transcoded SSE stream: {}",
              trailer.status().message());
    co_return absl::OkStatus();
  }
  for (SseEventPtr& out : *trailer) {
    CO_RETURN_IF_ERROR(co_await propagate_sse(std::move(out)));
  }
  co_return absl::OkStatus();
}

BindingUse TranscoderFilter::bindingUse() const {
  // A request `TO_IR` leg reads the client's path, as an instance without a request leg does for
  // the model its response may need; a request `FROM_IR` leg renders the backend's.
  const bool renders = config_->requestHandling() == TranscoderProto::FROM_IR;
  return {.request = !renders, .response = renders};
}

bool TranscoderFilter::handlesResponse() const {
  return config_->responseHandling() != TranscoderProto::DIRECTION_UNSPECIFIED;
}

absl::StatusOr<TranscoderFilter::Instructions> TranscoderFilter::readInstructions() {
  const StreamInfo::FilterState& filter_state = *filter_state_;
  const LLMProtocol route_target_protocol = target_protocol_;
  target_protocol_ = ResponseLlmProtocol::resolve(filter_state, target_protocol_);
  // If the client's schema is configured but the backend's is not, default the backend schema to
  // the client's.
  const bool backend_defaulted = target_protocol_ == LLMProtocol::Unspecified;
  if (backend_defaulted) {
    target_protocol_ = source_protocol_;
    config_->stats().backend_defaulted_.inc();
    ENVOY_LOG(debug, "transcoder: no backend API declared, assuming the client's {}",
              RequestLlmProtocol(source_protocol_).serializeAsString().value_or("?"));
  }

  Instructions instructions;
  absl::StatusOr<LlmBindingConstSharedPtr> response_binding =
      LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingResponse);
  if (!response_binding.ok()) {
    config_->stats().unresolved_.inc();
    return absl::FailedPreconditionError(absl::StrCat("transcoder: filter state `",
                                                      FilterStateKeys::BindingResponse,
                                                      "`: ", response_binding.status().message()));
  }
  instructions.response_binding = *std::move(response_binding);
  // The route's response binding is how the route's backend carries its API, so it lapses when
  // filter state names another; a defaulted backend is still the route's.
  if (instructions.response_binding == nullptr &&
      (backend_defaulted || target_protocol_ == route_target_protocol)) {
    instructions.response_binding = route_response_binding_;
  }
  if (const std::optional<absl::string_view> model =
          stringFromFilterState(filter_state, FilterStateKeys::ModelResolved);
      model.has_value()) {
    instructions.resolved_model = std::string(*model);
  }
  return instructions;
}

std::string TranscoderFilter::modelFromPath(const AiRequest& request) const {
  if (const LlmBindingRead* read = LlmBindingReadObject::fromFilterState(*filter_state_);
      read != nullptr) {
    return read->model;
  }
  if (request.protocol() == source_protocol_) {
    const std::optional<LlmBindingMatch>& match = request.bindingMatch();
    return match.has_value() ? match->path_match.model : "";
  }
  return config_->engine().modelFromRequestPath(source_protocol_, request_headers_.getPathValue(),
                                                request_binding_);
}

absl::Status TranscoderFilter::transcodeRequest(AiRequest& request,
                                                const Instructions& instructions,
                                                bool& unresolved) {
  absl::StatusOr<TranscodeLeg> leg = resolveLeg(config_->requestHandling(), PayloadKind::Request);
  if (!leg.ok()) {
    return leg.status();
  }

  // A `FROM_IR` leg validates against the target's schema inside the engine, so a document the
  // upstream would reject fails here rather than over the network.
  TranscodeContext ctx;
  ctx.request_path = request_headers_.getPathValue();
  // The engine reads no headers itself; the first value of a header is the one a binding sees.
  ctx.request_header = [this](absl::string_view name) -> std::optional<std::string> {
    const Http::HeaderMap::GetResult values = request_headers_.get(Http::LowerCaseString(name));
    if (values.empty()) {
      return std::nullopt;
    }
    return std::string(values[0]->value().getStringView());
  };
  ctx.request_binding = request_binding_;
  // The cached path match is for the request protocol, so reuse it only when it matches our
  // source dialect.
  if (leg->direction == TranscodeDirection::ToIr && request.protocol() == source_protocol_) {
    ctx.client_match = &request.bindingMatch();
  }
  ctx.arrived = LlmBindingReadObject::fromFilterState(*filter_state_);
  if (instructions.response_binding != nullptr) {
    ctx.response_binding = instructions.response_binding.get();
  } else if (ctx.arrived != nullptr && source_protocol_ == target_protocol_) {
    // A request whose API does not change leaves in the binding it arrived in.
    ctx.response_binding = ctx.arrived->binding.get();
  }
  ctx.resolved_model = instructions.resolved_model;
  const absl::Status status = config_->engine().transcode(*leg, ctx, request.json());
  if (!status.ok()) {
    unresolved = ctx.unresolved;
    if (unresolved) {
      config_->stats().unresolved_.inc();
    } else {
      config_->stats().failed_.inc();
    }
    return status;
  }
  if (ctx.read.has_value()) {
    recordRead(*std::move(ctx.read));
  } else if (request_binding_ != nullptr && leg->direction == TranscodeDirection::ToIr) {
    // The instruction was set on purpose, so a path it does not match is more likely a
    // misconfiguration than intent. The request still goes through on what the body says.
    ENVOY_LOG(debug, "transcoder: the request binding does not match the request path `{}`",
              ctx.request_path);
  }
  request_model_ = !ctx.ir_model.empty() ? std::move(ctx.ir_model) : modelFromPath(request);
  if (ctx.rewritten_path.has_value()) {
    request_headers_.setPath(*ctx.rewritten_path);
  }
  // The binding's header edits, applied here because the engine owns no headers: the headers
  // themselves are held back until the AI filters finish, so these reach the upstream.
  for (const HeaderMutation& mutation : ctx.header_mutations) {
    const Http::LowerCaseString name(mutation.name);
    if (mutation.value.has_value()) {
      request_headers_.setCopy(name, *mutation.value);
    } else {
      request_headers_.remove(name);
    }
  }
  return absl::OkStatus();
}

void TranscoderFilter::recordRead(LlmBindingRead&& read) {
  // Set once per stream, so no other stream sees it; a read already there is left alone.
  if (filter_state_->hasDataWithName(FilterStateKeys::BindingRead)) {
    ENVOY_LOG(debug, "transcoder: {} is already set", FilterStateKeys::BindingRead);
    return;
  }
  filter_state_->setData(FilterStateKeys::BindingRead,
                         std::make_shared<LlmBindingReadObject>(std::move(read)),
                         StreamInfo::FilterState::LifeSpan::FilterChain);
}

std::optional<TranscodeLeg> TranscoderFilter::responseLeg(PayloadKind kind) {
  if (config_->responseHandling() == TranscoderProto::DIRECTION_UNSPECIFIED) {
    return std::nullopt;
  }
  absl::StatusOr<TranscodeLeg> leg = resolveLeg(config_->responseHandling(), kind);
  if (!leg.ok()) {
    ENVOY_LOG(debug, "transcoder: forwarding the response untranslated: {}",
              leg.status().message());
    return std::nullopt;
  }
  return *leg;
}

// A request goes from the client's dialect (the route's request protocol) to the backend's (its
// response protocol), and a response the other way; the dialect a leg needs is the non-IR end of
// its hop. Every dialect rule is the engine's: the filter only picks the leg.
absl::StatusOr<TranscodeLeg> TranscoderFilter::resolveLeg(TranscoderProto::Direction handling,
                                                          PayloadKind kind) {
  const bool to_ir = handling == TranscoderProto::TO_IR;
  const bool client_side = (kind == PayloadKind::Request) == to_ir;
  const LLMProtocol dialect = client_side ? source_protocol_ : target_protocol_;
  if (dialect == LLMProtocol::Unspecified) {
    config_->stats().unresolved_.inc();
    return absl::InvalidArgumentError(
        client_side
            ? "transcoder: the route declared no wire API, so the client's schema is unknown"
            : "transcoder: no target backend protocol is set, so the backend's schema is "
              "unknown");
  }
  return TranscodeLeg{kind, to_ir ? TranscodeDirection::ToIr : TranscodeDirection::FromIr, dialect};
}

TranscodeContext TranscoderFilter::responseContext() const {
  TranscodeContext ctx;
  ctx.request_model = request_model_;
  ctx.now_unix_seconds = created_;
  return ctx;
}

} // namespace Transcoder
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
