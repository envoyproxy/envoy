#include "source/extensions/tracers/opentelemetry/tracer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "envoy/config/trace/v3/opentelemetry.pb.h"

#include "source/common/common/empty_string.h"
#include "source/common/common/hex.h"
#include "source/common/tracing/common_values.h"
#include "source/common/tracing/trace_context_impl.h"
#include "source/common/tracing/tracer_impl.h"
#include "source/common/version/version.h"
#include "source/extensions/tracers/opentelemetry/b3_span_context.h"
#include "source/extensions/tracers/opentelemetry/otlp_utils.h"
#include "source/extensions/tracers/opentelemetry/span_context_extractor.h"

#include "absl/strings/numbers.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.pb.h"
#include "opentelemetry/proto/trace/v1/trace.pb.h"

namespace Envoy {
namespace Extensions {
namespace Tracers {
namespace OpenTelemetry {

constexpr absl::string_view kDefaultVersion = "00";
// The sampled bit of the W3C trace flags carried in the low 8 bits of the OTLP span flags.
// See https://www.w3.org/TR/trace-context/#sampled-flag.
constexpr uint32_t TraceFlagsSampledMask = 0x1;

using opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest;

namespace {

const Tracing::TraceContextHandler& traceParentHeader() {
  CONSTRUCT_ON_FIRST_USE(Tracing::TraceContextHandler, "traceparent");
}

const Tracing::TraceContextHandler& traceStateHeader() {
  CONSTRUCT_ON_FIRST_USE(Tracing::TraceContextHandler, "tracestate");
}

void callSampler(const SamplerSharedPtr& sampler, const StreamInfo::StreamInfo& stream_info,
                 const std::optional<SpanContext> span_context, Span& new_span,
                 const std::string& operation_name,
                 OptRef<const Tracing::TraceContext> trace_context) {
  if (!sampler) {
    return;
  }
  const auto sampling_result =
      sampler->shouldSample(stream_info, span_context, new_span.getTraceId(), operation_name,
                            new_span.spankind(), trace_context, {});
  new_span.setSampled(sampling_result.isSampled());

  if (sampling_result.attributes) {
    for (auto const& attribute : *sampling_result.attributes) {
      new_span.setSamplerAttribute(attribute.first, attribute.second);
    }
  }
  if (!sampling_result.tracestate.empty()) {
    new_span.setTracestate(sampling_result.tracestate);
  }
}

struct SemanticConventionAttribute {
  absl::string_view name;
  bool is_int;
};

std::optional<SemanticConventionAttribute>
semanticConventionAttribute(Tracing::WellKnownTagName name,
                            ::opentelemetry::proto::trace::v1::Span::SpanKind span_kind) {
  switch (name) {
  case Tracing::WellKnownTagName::HttpMethod:
    return SemanticConventionAttribute{"http.request.method", false};
  case Tracing::WellKnownTagName::HttpStatusCode:
    return SemanticConventionAttribute{"http.response.status_code", true};
  case Tracing::WellKnownTagName::HttpUrl:
    if (span_kind != ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT) {
      return std::nullopt;
    }
    return SemanticConventionAttribute{"url.full", false};
  case Tracing::WellKnownTagName::RequestSize:
    return SemanticConventionAttribute{"http.request.body.size", true};
  case Tracing::WellKnownTagName::ResponseSize:
    return SemanticConventionAttribute{"http.response.body.size", true};
  case Tracing::WellKnownTagName::RetryCount:
    return SemanticConventionAttribute{"http.request.resend_count", true};
  case Tracing::WellKnownTagName::UserAgent:
    return SemanticConventionAttribute{"user_agent.original", false};
  default:
    return std::nullopt;
  }
}

bool isPlaceholderTagValue(Tracing::WellKnownTagName name, absl::string_view value) {
  return (name == Tracing::WellKnownTagName::UserAgent && value == "-") ||
         (name == Tracing::WellKnownTagName::HttpStatusCode && value == "0");
}

} // namespace

Span::Span(const std::string& name, const StreamInfo::StreamInfo& stream_info,
           SystemTime start_time, Envoy::TimeSource& time_source, Tracer& parent_tracer,
           OTelSpanKind span_kind, bool use_local_decision)
    : stream_info_(stream_info), parent_tracer_(parent_tracer), time_source_(time_source),
      use_local_decision_(use_local_decision) {
  span_ = ::opentelemetry::proto::trace::v1::Span();

  span_.set_kind(span_kind);

  span_.set_name(name);
  span_.set_start_time_unix_nano(std::chrono::nanoseconds(start_time.time_since_epoch()).count());
}

Tracing::SpanPtr Span::spawnChild(const Tracing::Config&, const std::string& name,
                                  SystemTime start_time) {
  // Build span_context from the current span, then generate the child span from that context.
  SpanContext span_context(kDefaultVersion, getTraceId(), spanId(), sampled(),
                           std::string(tracestate()), /*is_remote=*/false);
  return parent_tracer_.startSpan(name, stream_info_, start_time, span_context, {},
                                  ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT,
                                  preserve_headers_);
}

void Span::updateParent(const Tracing::TraceContext& trace_context, bool preserve_headers) {
  SpanContextExtractor extractor(trace_context);
  absl::StatusOr<SpanContext> context = extractor.extractSpanContext();
  if (!context.ok()) {
    ENVOY_LOG(debug, "Unable to extract span context in updateParent: {}", context.status());
    return;
  }
  preserve_headers_ = preserve_headers;

  setParentContextIsRemote(context->isRemote());
  setTraceId(context->traceId());
  setParentId(context->spanId());
  setTracestate("");

  // Don't let a route refresh reset the sampled flag. See
  // `ConnectionManagerImpl::ActiveStream::refreshTracing()`.
  disableLocalDecision();

  const Tracing::Decision tracing_decision =
      Tracing::TracerUtility::shouldTraceRequest(stream_info_);

  // Resample now that we have the correct trace context.
  if (parent_tracer_.sampler() != nullptr) {
    ENVOY_LOG(debug, "Resampling in updateParent");
    clearSamplerAttributes();
    callSampler(parent_tracer_.sampler(), stream_info_,
                /*span_context=*/*context,
                /*new_span=*/*this, std::string(name()), trace_context);
    if (!tracing_decision.traced) {
      setSampled(false);
    }
    return;
  }

  if (!context->tracestate().empty()) {
    setTracestate(context->tracestate());
  }
  setSampled(tracing_decision.traced && context->sampled());
}

void Span::finishSpan() {
  // Call into the parent tracer so we can access the shared exporter.
  span_.set_end_time_unix_nano(
      std::chrono::nanoseconds(time_source_.systemTime().time_since_epoch()).count());
  // Bits 0-7 of the span flags carry the W3C trace flags; bits 8 and 9 encode the tri-state
  // "is the parent context remote" (unknown/local/remote). The parent's remoteness is always
  // known here, so the HAS_IS_REMOTE bit is set unconditionally.
  uint32_t flags = static_cast<uint32_t>(
      ::opentelemetry::proto::trace::v1::SPAN_FLAGS_CONTEXT_HAS_IS_REMOTE_MASK);
  if (parent_context_is_remote_) {
    flags |=
        static_cast<uint32_t>(::opentelemetry::proto::trace::v1::SPAN_FLAGS_CONTEXT_IS_REMOTE_MASK);
  }
  if (sampled()) {
    flags |= TraceFlagsSampledMask;
  }
  span_.set_flags(flags);
  ENVOY_LOG(trace, "Span finished: name={}, trace_id={}, span_id={}, sampled={}, duration_us={}",
            span_.name(), getTraceId(), getSpanId(), sampled(),
            (span_.end_time_unix_nano() - span_.start_time_unix_nano()) / 1000);
  if (sampled()) {
    parent_tracer_.sendSpan(span_);
  } else {
    ENVOY_LOG(debug, "Span not sampled, skipping export: trace_id={}, span_id={}", getTraceId(),
              getSpanId());
  }
}

void Span::setOperation(absl::string_view operation) { span_.set_name(operation); };

void Span::injectContext(Tracing::TraceContext& trace_context,
                         const Tracing::UpstreamContext& upstream) {
  if (preserve_headers_ && !upstream.async_client_span_) {
    return;
  }
  std::string trace_id_hex = absl::BytesToHexString(span_.trace_id());
  std::string span_id_hex = absl::BytesToHexString(span_.span_id());
  for (const TraceContextFormat format : parent_tracer_.outgoingTraceContext()) {
    switch (format) {
    case envoy::config::trace::v3::OpenTelemetryConfig::TRACE_CONTEXT: {
      std::vector<uint8_t> trace_flags_vec{sampled()};
      std::string trace_flags_hex = Hex::encode(trace_flags_vec);
      std::string traceparent_header_value =
          absl::StrCat(kDefaultVersion, "-", trace_id_hex, "-", span_id_hex, "-", trace_flags_hex);
      // Set the traceparent in the trace_context.
      traceParentHeader().setRefKey(trace_context, traceparent_header_value);
      // Also set the tracestate.
      traceStateHeader().setRefKey(trace_context, span_.trace_state());
      break;
    }
    case envoy::config::trace::v3::OpenTelemetryConfig::B3:
      injectB3SingleHeader(trace_context, trace_id_hex, span_id_hex, sampled());
      break;
    case envoy::config::trace::v3::OpenTelemetryConfig::B3_MULTI:
      injectB3MultiHeaders(trace_context, trace_id_hex, span_id_hex, sampled());
      break;
    default:
      PANIC_DUE_TO_CORRUPT_ENUM;
    }
  }
}

void Span::setAttribute(absl::string_view name, const OTelAttribute& attribute_value) {
  // The attribute key MUST be a non-null and non-empty string.
  if (name.empty()) {
    return;
  }
  // Attribute keys MUST be unique.
  // If a value already exists for this key, overwrite it.
  for (auto& key_value : *span_.mutable_attributes()) {
    if (key_value.key() == name) {
      OtlpUtils::populateAnyValue(*key_value.mutable_value(), attribute_value);
      return;
    }
  }
  // If we haven't found an existing match already, we can add a new key/value.
  opentelemetry::proto::common::v1::KeyValue key_value =
      opentelemetry::proto::common::v1::KeyValue();
  opentelemetry::proto::common::v1::AnyValue value_proto =
      opentelemetry::proto::common::v1::AnyValue();
  OtlpUtils::populateAnyValue(value_proto, attribute_value);
  key_value.set_key(std::string{name});
  *key_value.mutable_value() = value_proto;
  *span_.add_attributes() = key_value;
}

void Span::setSamplerAttribute(absl::string_view name, const OTelAttribute& value) {
  setAttribute(name, value);
  sampler_attribute_keys_.emplace(name);
}

void Span::clearSamplerAttributes() {
  auto* attributes = span_.mutable_attributes();
  attributes->erase(std::remove_if(attributes->begin(), attributes->end(),
                                   [this](const opentelemetry::proto::common::v1::KeyValue& kv) {
                                     return sampler_attribute_keys_.contains(kv.key());
                                   }),
                    attributes->end());
  sampler_attribute_keys_.clear();
}

::opentelemetry::proto::trace::v1::Status_StatusCode
convertGrpcStatusToTraceStatusCode(::opentelemetry::proto::trace::v1::Span_SpanKind kind,
                                   absl::string_view value) {
  uint64_t grpc_status_code;
  if (!absl::SimpleAtoi(value, &grpc_status_code)) {
    // If the value is not a number, we can't map it to a status code.
    // In this case, we should leave the status code unset.
    return ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_UNSET;
  }

  Grpc::Status::GrpcStatus grpc_status = static_cast<Grpc::Status::GrpcStatus>(grpc_status_code);
  // Check mapping https://opentelemetry.io/docs/specs/semconv/rpc/grpc/#grpc-status
  if (kind == ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT) {
    if (grpc_status == Grpc::Status::WellKnownGrpcStatus::Ok) {
      return ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_UNSET;
    }
    return ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_ERROR;
  }

  // SPAN_KIND_SERVER
  switch (grpc_status) {
  case Grpc::Status::WellKnownGrpcStatus::Unknown:
  case Grpc::Status::WellKnownGrpcStatus::DeadlineExceeded:
  case Grpc::Status::WellKnownGrpcStatus::Unimplemented:
  case Grpc::Status::WellKnownGrpcStatus::Internal:
  case Grpc::Status::WellKnownGrpcStatus::Unavailable:
  case Grpc::Status::WellKnownGrpcStatus::DataLoss:
    return ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_ERROR;
  default:
    return ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_UNSET;
  }
}

void Span::setTag(absl::string_view name, absl::string_view value) {
  setAttribute(name, normalizeTagValueAndUpdateStatus(name, value));
}

void Span::setTag(Tracing::WellKnownTagName name, absl::string_view value) {
  const absl::string_view legacy_name = Tracing::wellKnownTagNameToView(name);
  value = normalizeTagValueAndUpdateStatus(legacy_name, value);
  const std::optional<SemanticConventionAttribute> attribute =
      semanticConventionAttribute(name, span_.kind());
  if (!attribute.has_value() || parent_tracer_.emitLegacyTags()) {
    setAttribute(legacy_name, value);
  }
  if (!attribute.has_value() || !parent_tracer_.emitSemanticConventionTags() ||
      isPlaceholderTagValue(name, value)) {
    return;
  }
  int64_t int_value;
  if (attribute->is_int && absl::SimpleAtoi(value, &int_value)) {
    setAttribute(attribute->name, int_value);
  } else {
    setAttribute(attribute->name, value);
  }
}

absl::string_view Span::normalizeTagValueAndUpdateStatus(absl::string_view name,
                                                         absl::string_view value) {
  if (name == Tracing::wellKnownTagNameToView(Tracing::Tags::get().HttpMethod)) {
    static constexpr std::array<absl::string_view, 10> KnownMethods{
        "CONNECT", "DELETE", "GET", "HEAD", "OPTIONS", "PATCH", "POST", "PUT", "QUERY", "TRACE"};
    if (std::find(KnownMethods.begin(), KnownMethods.end(), value) == KnownMethods.end()) {
      value = "_OTHER";
    }
  }
  if (name == Tracing::wellKnownTagNameToView(Tracing::Tags::get().GrpcStatusCode)) {
    span_.mutable_status()->set_code(convertGrpcStatusToTraceStatusCode(span_.kind(), value));
  } else if (name == Tracing::wellKnownTagNameToView(Tracing::Tags::get().HttpStatusCode)) {
    uint64_t status_code;
    // For HTTP status codes in the 5xx range, as well as any other code the client failed to
    // interpret, span status MUST be set to Error.
    //
    // For HTTP status codes in the 4xx range span status MUST be left unset in case of
    // SpanKind.SERVER and MUST be set to Error in case of SpanKind.CLIENT.
    if (absl::SimpleAtoi(value, &status_code)) {
      if (status_code >= 500 ||
          (status_code >= 400 &&
           span_.kind() == ::opentelemetry::proto::trace::v1::Span::SPAN_KIND_CLIENT)) {
        span_.mutable_status()->set_code(
            ::opentelemetry::proto::trace::v1::Status::STATUS_CODE_ERROR);
      }
    }
  }
  return value;
}

void Span::setTypedTag(absl::string_view name, absl::string_view value,
                       Tracing::TagValueType type) {
  switch (type) {
  case Tracing::TagValueType::Int: {
    int64_t int_value = 0;
    if (absl::SimpleAtoi(value, &int_value)) {
      setAttribute(name, int_value);
      return;
    }
    break;
  }
  case Tracing::TagValueType::Double: {
    double double_value = 0;
    if (absl::SimpleAtod(value, &double_value)) {
      setAttribute(name, double_value);
      return;
    }
    break;
  }
  case Tracing::TagValueType::Bool: {
    bool bool_value = false;
    if (absl::SimpleAtob(value, &bool_value)) {
      setAttribute(name, bool_value);
      return;
    }
    break;
  }
  case Tracing::TagValueType::String:
    break;
  }
  setTag(name, value);
}

void Span::reserveTags(size_t size) {
  auto* attributes = span_.mutable_attributes();
  attributes->Reserve(attributes->size() + size);
}

void Span::log(SystemTime timestamp, const std::string& event) {
  if (event.empty()) {
    return;
  }

  ::opentelemetry::proto::trace::v1::Span::Event span_event =
      ::opentelemetry::proto::trace::v1::Span::Event();
  span_event.set_time_unix_nano(std::chrono::nanoseconds(timestamp.time_since_epoch()).count());
  span_event.set_name(std::string{event});

  *span_.add_events() = span_event;
}

Tracer::Tracer(OpenTelemetryTraceExporterPtr exporter, Envoy::TimeSource& time_source,
               Random::RandomGenerator& random, Runtime::Loader& runtime,
               Event::Dispatcher& dispatcher, OpenTelemetryTracerStats tracing_stats,
               const ResourceConstSharedPtr resource, SamplerSharedPtr sampler,
               uint64_t max_cache_size, bool set_instrumentation_scope,
               TraceContextFormats outgoing_trace_context,
               const envoy::config::trace::v3::OpenTelemetryConfig::OtelSemconvStabilityOptIn&
                   otel_semconv_stability_opt_in)
    : exporter_(std::move(exporter)), time_source_(time_source), random_(random), runtime_(runtime),
      tracing_stats_(tracing_stats), resource_(resource), sampler_(sampler),
      max_cache_size_(max_cache_size), set_instrumentation_scope_(set_instrumentation_scope),
      outgoing_trace_context_(std::move(outgoing_trace_context)),
      emit_legacy_tags_(!otel_semconv_stability_opt_in.has_emit_legacy_tags() ||
                        otel_semconv_stability_opt_in.emit_legacy_tags().value()),
      emit_semantic_convention_tags_(
          otel_semconv_stability_opt_in.has_emit_semantic_convention_tags() &&
          otel_semconv_stability_opt_in.emit_semantic_convention_tags().value()) {
  flush_timer_ = dispatcher.createTimer([this]() -> void {
    tracing_stats_.timer_flushed_.inc();
    flushSpans();
    enableTimer();
  });
  enableTimer();
}

void Tracer::enableTimer() {
  const uint64_t flush_interval =
      runtime_.snapshot().getInteger("tracing.opentelemetry.flush_interval_ms", 5000U);
  flush_timer_->enableTimer(std::chrono::milliseconds(flush_interval));
}

void Tracer::flushSpans() {
  if (span_buffer_.empty()) {
    return;
  }

  if (!exporter_) {
    ENVOY_LOG_EVERY_POW_2(warn,
                          "Skipping log request to OpenTelemetry: no exporter "
                          "configured; dropping {} spans",
                          span_buffer_.size());
    tracing_stats_.spans_dropped_.add(span_buffer_.size());
    span_buffer_.clear();
    return;
  }

  ExportTraceServiceRequest request;
  // A request consists of ResourceSpans.
  ::opentelemetry::proto::trace::v1::ResourceSpans* resource_span = request.add_resource_spans();
  resource_span->set_schema_url(resource_->schema_url_);

  // add resource attributes
  for (auto const& att : resource_->attributes_) {
    opentelemetry::proto::common::v1::KeyValue key_value =
        opentelemetry::proto::common::v1::KeyValue();
    opentelemetry::proto::common::v1::AnyValue value_proto =
        opentelemetry::proto::common::v1::AnyValue();
    value_proto.set_string_value(std::string{att.second});
    key_value.set_key(std::string{att.first});
    *key_value.mutable_value() = value_proto;
    (*resource_span->mutable_resource()->add_attributes()) = key_value;
  }

  ::opentelemetry::proto::trace::v1::ScopeSpans* scope_span = resource_span->add_scope_spans();

  if (set_instrumentation_scope_) {
    // set the instrumentation scope name and version
    *scope_span->mutable_scope()->mutable_name() = "envoy";
    *scope_span->mutable_scope()->mutable_version() = Envoy::VersionInfo::version();
  }

  for (const auto& pending_span : span_buffer_) {
    (*scope_span->add_spans()) = pending_span;
  }
  tracing_stats_.spans_sent_.add(span_buffer_.size());
  ENVOY_LOG(debug, "Exporting {} span(s) to OpenTelemetry trace collector", span_buffer_.size());
  if (!exporter_->log(request)) {
    // TODO: should there be any sort of retry here?
    tracing_stats_.spans_export_failed_.add(span_buffer_.size());
    ENVOY_LOG(debug, "Unsuccessful log request to OpenTelemetry trace collector; {} span(s) lost",
              span_buffer_.size());
  }
  span_buffer_.clear();
}

void Tracer::sendSpan(::opentelemetry::proto::trace::v1::Span& span) {
  if (span_buffer_.size() >= max_cache_size_) {
    ENVOY_LOG_EVERY_POW_2(
        warn,
        "Span buffer size exceeded maximum limit. Discarding span. Current size: {}, Max size: {}",
        span_buffer_.size(), max_cache_size_);
    tracing_stats_.spans_dropped_.inc();
    flushSpans();
    return;
  }
  span_buffer_.push_back(span);
  const uint64_t min_flush_spans =
      runtime_.snapshot().getInteger("tracing.opentelemetry.min_flush_spans", 5U);
  ENVOY_LOG(trace, "Span buffered for export: name={}, buffered={}, min_flush_spans={}",
            span.name(), span_buffer_.size(), min_flush_spans);
  if (span_buffer_.size() >= min_flush_spans) {
    flushSpans();
  }
}

Tracing::SpanPtr Tracer::startSpan(const std::string& operation_name,
                                   const StreamInfo::StreamInfo& stream_info, SystemTime start_time,
                                   Tracing::Decision tracing_decision,
                                   OptRef<const Tracing::TraceContext> trace_context,
                                   OTelSpanKind span_kind) {
  // If reached here, then this is main span for request and there is no previous span context.
  // If the custom sampler is set, then the Envoy tracing decision is ignored and the custom sampler
  // should make a sampling decision, otherwise the local Envoy tracing decision is used.
  const bool use_local_decision = sampler_ == nullptr;

  // Create an Tracers::OpenTelemetry::Span class that will contain the OTel span.
  auto new_span = std::make_unique<Span>(operation_name, stream_info, start_time, time_source_,
                                         *this, span_kind, use_local_decision);
  uint64_t trace_id_high = random_.random();
  uint64_t trace_id = random_.random();
  new_span->setTraceId(absl::StrCat(Hex::uint64ToHex(trace_id_high), Hex::uint64ToHex(trace_id)));
  uint64_t span_id = random_.random();
  new_span->setId(Hex::uint64ToHex(span_id));
  if (sampler_) {
    callSampler(sampler_, stream_info, std::nullopt, *new_span, operation_name, trace_context);
  } else {
    new_span->setSampled(tracing_decision.traced);
  }
  ENVOY_LOG(trace,
            "Span created (new trace): name={}, trace_id={}, span_id={}, kind={}, sampled={}, "
            "sampler={}",
            operation_name, new_span->getTraceId(), new_span->getSpanId(),
            static_cast<int>(span_kind), new_span->sampled(), sampler_ ? "custom" : "local");
  return new_span;
}

Tracing::SpanPtr Tracer::startSpan(const std::string& operation_name,
                                   const StreamInfo::StreamInfo& stream_info, SystemTime start_time,
                                   const SpanContext& parent_context,
                                   OptRef<const Tracing::TraceContext> trace_context,
                                   OTelSpanKind span_kind, bool preserve_headers) {
  // If reached here, then this is main span for request with a parent context or this is
  // subsequent spans. Ignore the Envoy tracing decision anyway.

  // Create a new span and populate details from the span context.
  auto new_span = std::make_unique<Span>(operation_name, stream_info, start_time, time_source_,
                                         *this, span_kind, false);
  new_span->setPreserveHeaders(preserve_headers);
  new_span->setParentContextIsRemote(parent_context.isRemote());
  new_span->setTraceId(parent_context.traceId());
  if (!parent_context.spanId().empty()) {
    new_span->setParentId(parent_context.spanId());
  }
  // Generate a new identifier for the span id.
  uint64_t span_id = random_.random();
  new_span->setId(Hex::uint64ToHex(span_id));
  if (sampler_) {
    // Sampler should make a sampling decision and set tracestate
    callSampler(sampler_, stream_info, parent_context, *new_span, operation_name, trace_context);
  } else {
    // Respect the previous span's sampled flag.
    new_span->setSampled(parent_context.sampled());
    if (!parent_context.tracestate().empty()) {
      new_span->setTracestate(parent_context.tracestate());
    }
  }
  ENVOY_LOG(trace,
            "Span created (from parent context): name={}, trace_id={}, span_id={}, "
            "parent_span_id={}, parent_is_remote={}, kind={}, sampled={}, sampler={}",
            operation_name, new_span->getTraceId(), new_span->getSpanId(), parent_context.spanId(),
            parent_context.isRemote(), static_cast<int>(span_kind), new_span->sampled(),
            sampler_ ? "custom" : "local");
  return new_span;
}

} // namespace OpenTelemetry
} // namespace Tracers
} // namespace Extensions
} // namespace Envoy
