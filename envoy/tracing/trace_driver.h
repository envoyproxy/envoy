#pragma once

#include <memory>
#include <string>

#include "envoy/common/pure.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/tracing/trace_config.h"
#include "envoy/tracing/trace_context.h"
#include "envoy/tracing/trace_tag.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Tracing {

class Span;
using SpanPtr = std::unique_ptr<Span>;

/**
 * The desired value type for a typed span tag. Tracers that support typed span
 * attributes (e.g. OpenTelemetry) may emit the tag as a native attribute of this
 * type; tracers without such support keep treating the value as a string.
 */
enum class TagValueType { String, Int, Double, Bool };

/**
 * The upstream service type.
 */
enum class ServiceType {
  // Service type is unknown.
  Unknown,
  // Service is treated as HTTP.
  Http,
  // Service is treated as GoogleGrpc.
  GoogleGrpc,
  // Service is treated as EnvoyGrpc.
  EnvoyGrpc
};

/**
 * Contains upstream context information essential for the injectContext process.
 *
 * @param host Optional reference to the upstream host description.
 * @param cluster Optional reference to the upstream cluster information.
 * @param service_type The type of service the upstream context relates to.
 * @param async_client_span Indicates if the injectContext originates from an asynchronous
 * client.
 */
struct UpstreamContext {
  UpstreamContext(const Upstream::HostDescription* host = nullptr,
                  const Upstream::ClusterInfo* cluster = nullptr,
                  const ServiceType service_type = ServiceType::Unknown,
                  const bool async_client_span = false)
      : host_(makeOptRefFromPtr(host)), cluster_(makeOptRefFromPtr(cluster)),
        service_type_(service_type), async_client_span_(async_client_span) {}

  OptRef<const Upstream::HostDescription> host_;
  OptRef<const Upstream::ClusterInfo> cluster_;
  const ServiceType service_type_;

  // TODO(botengyao): further distinction for the shared upstream code path can be
  // added if needed. Setting this flag to true only means it is called from async
  // client at current stage.
  const bool async_client_span_;
};

/**
 * Basic abstraction for span.
 */
class Span {
public:
  virtual ~Span() = default;

  /**
   * Set the operation name.
   * @param operation the operation name
   */
  virtual void setOperation(absl::string_view operation) PURE;

  /**
   * Attach metadata to a Span, to be handled in an implementation-dependent fashion.
   * @param name the name of the tag
   * @param value the value to associate with the tag
   */
  virtual void setTag(absl::string_view name, absl::string_view value) PURE;

  /**
   * Attach metadata to a Span using a structured Tag definition.
   * Implementations can override this to specialize tag naming based on ID (e.g. OTel).
   * @param tag the tag metadata object
   * @param value the value to associate with the tag
   */
  virtual void setTag(const Tag& tag, absl::string_view value) {
    setTag(tag.name(), value);
  }

  /**
   * Attach a typed tag to a Span.
   *
   * The value is provided as its string representation together with the desired
   * type. The default implementation ignores the type and records the original
   * string via setTag(), so tracers without typed-attribute support keep their
   * existing behavior and never rewrite the value. Tracers such as OpenTelemetry
   * override this to emit a native typed span attribute when the value parses,
   * falling back to a string tag otherwise.
   * @param name the name of the tag
   * @param value the string representation of the tag value
   * @param type the desired value type
   */
  virtual void setTypedTag(absl::string_view name, absl::string_view value,
                           TagValueType /* type */) {
    setTag(name, value);
  }

  /**
   * Reserve capacity for additional tags.
   * @param size number of tags that will be set
   */
  virtual void reserveTags(size_t /* size */) {}

  /**
   * Record an event associated with a span, to be handled in an implementation-dependent fashion.
   * @param timestamp the time of the event.
   * @param event the name of the event.
   */
  virtual void log(SystemTime timestamp, const std::string& event) PURE;

  /**
   * Capture the final duration for this Span and carry out any work necessary to complete it.
   * Once this method is called, the Span may be safely discarded.
   */
  virtual void finishSpan() PURE;

  /**
   * Mutate the provided headers with the context necessary to propagate this
   * (implementation-specific) trace.
   * @param request_headers the headers to which propagation context will be added
   * @param upstream upstream context info
   */
  virtual void injectContext(TraceContext& trace_conext, const UpstreamContext& upstream) PURE;

  /**
   * Create and start a child Span, with this Span as its parent in the trace.
   * @param config the tracing configuration
   * @param name operation name captured by the spawned child
   * @param start_time initial start time for the operation captured by the child
   */
  virtual SpanPtr spawnChild(const Config& config, const std::string& name,
                             SystemTime start_time) PURE;

  /**
   * This method overrides any previous sampling decision associated with the trace instance.
   * If the sampled parameter is false, this span and any subsequent child spans
   * are not reported to the tracing system.
   * @param sampled whether the span and any subsequent child spans should be sampled
   */
  virtual void setSampled(bool sampled) PURE;

  /**
   * @return whether this span will be exported to the tracing backend. The HTTP connection
   * manager may skip finalize-time tag work for spans that return false, since those tags
   * would be discarded by the driver anyway.
   *
   * If the driver cannot conclusively determine that the span will be dropped, it MUST
   * return true so that the span is fully populated and suitable for export.
   */
  virtual bool exportedSpan() const PURE;

  /**
   * When the startSpan() of tracer is called, the Envoy tracing decision is passed to the
   * tracer to help determine whether the span should be sampled.
   *
   * But note that the tracer may have its own sampling decision logic (e.g. custom sampler,
   * external tracing context, etc.), and it may not use the Envoy tracing decision at all,
   * then the decision may be ignored by the tracer.
   *
   * The method is used to return whether the Envoy tracing decision is used by the tracer
   * or not.
   *
   * When the Envoy tracing decision is refreshed because route refresh or other reasons, if
   * the Envoy tracing decision is used by the tracer, the sampled value will be updated
   * by the HTTP connection manager based on the new Envoy tracing decision.
   */
  virtual bool useLocalDecision() const PURE;

  /**
   * Stop using the Envoy local tracing decision for this span. After this is called the connection
   * manager will not re-derive the sampling decision on a later route refresh, so a decision set
   * via setSampled is kept. The default implementation is a no-op and is overridden by tracers that
   * support this.
   */
  virtual void disableLocalDecision() {}

  /**
   * Retrieve a key's value from the span's baggage.
   * This baggage data could've been set by this span or any parent spans.
   * @param key baggage key
   * @return the baggage's value for the given input key
   */
  virtual std::string getBaggage(absl::string_view key) PURE;

  /**
   * Set a key/value pair in the current span's baggage.
   * All subsequent child spans will have access to this baggage.
   * @param key baggage key
   * @param key baggage value
   */
  virtual void setBaggage(absl::string_view key, absl::string_view value) PURE;

  /**
   * Retrieve the trace ID associated with this span.
   * The trace id may be generated for this span, propagated by parent spans, or
   * not created yet.
   * @return trace ID
   */
  virtual std::string getTraceId() const PURE;

  /**
   * Retrieve the span's identifier.
   * @return span ID as a hex string
   */
  virtual std::string getSpanId() const PURE;

  /**
   * Retrieve the span's tracestate. This may not have meaning for all
   * implementors.
   * @return span's tracestate
   */
  virtual std::string getTracestate() const { return ""; }

  /**
   * Reparent this span based on the given trace context.
   */
  virtual void updateParent([[maybe_unused]] const TraceContext& context,
                            [[maybe_unused]] bool preserve_headers) {}
};

/**
 * Tracing driver is responsible for span creation.
 */
class Driver {
public:
  virtual ~Driver() = default;

  /**
   * Start driver specific span.
   */
  virtual SpanPtr startSpan(const Config& config, TraceContext& trace_context,
                            const StreamInfo::StreamInfo& stream_info,
                            const std::string& operation_name,
                            Tracing::Decision tracing_decision) PURE;
};

using DriverPtr = std::unique_ptr<Driver>;
using DriverSharedPtr = std::shared_ptr<Driver>;

} // namespace Tracing
} // namespace Envoy
