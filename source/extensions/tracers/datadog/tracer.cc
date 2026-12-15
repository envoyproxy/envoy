#include "source/extensions/tracers/datadog/tracer.h"

#include <memory>
#include <utility>

#include "envoy/tracing/trace_context.h"

#include "source/common/common/assert.h"
#include "source/common/config/utility.h"
#include "source/common/tracing/null_span_impl.h"
#include "source/extensions/tracers/datadog/agent_http_client.h"
#include "source/extensions/tracers/datadog/dict_util.h"
#include "source/extensions/tracers/datadog/event_scheduler.h"
#include "source/extensions/tracers/datadog/logger.h"
#include "source/extensions/tracers/datadog/span.h"
#include "source/extensions/tracers/datadog/time_util.h"

#include "datadog/dict_reader.h"
#include "datadog/error.h"
#include "datadog/sampling_priority.h"
#include "datadog/span_config.h"
#include "datadog/trace_segment.h"
#include "datadog/tracer_config.h"

namespace Envoy {
namespace Extensions {
namespace Tracers {
namespace Datadog {
namespace {

std::shared_ptr<Tracer::ThreadLocalTracer> makeThreadLocalTracer(
    datadog::tracing::TracerConfig config, Upstream::ClusterManager& cluster_manager,
    const std::string& collector_cluster, const std::string& collector_reference_host,
    TracerStats& tracer_stats, Event::Dispatcher& dispatcher, spdlog::logger& logger,
    TimeSource& time_source) {
  config.logger = std::make_shared<Logger>(logger);
  config.agent.event_scheduler = std::make_shared<EventScheduler>(dispatcher);
  auto http_client = std::make_shared<AgentHTTPClient>(
      cluster_manager, collector_cluster, collector_reference_host, tracer_stats, time_source);
  config.agent.http_client = http_client;

  // Disable telemetry to avoid needing a separate HTTP client for telemetry.
  // Envoy has its own telemetry system and doesn't need dd-trace-cpp's telemetry.
  config.telemetry.enabled = false;

  datadog::tracing::Expected<datadog::tracing::FinalizedTracerConfig> maybe_config =
      datadog::tracing::finalize_config(config);
  if (datadog::tracing::Error* error = maybe_config.if_error()) {
    datadog::tracing::StringView prefix =
        "Unable to configure Datadog tracer. Tracing is now disabled. Error: ";
    config.logger->log_error(error->with_prefix(prefix));
    return std::make_shared<Tracer::ThreadLocalTracer>();
  }

  return std::make_shared<Tracer::ThreadLocalTracer>(*maybe_config, std::move(http_client));
}

} // namespace

Tracer::ThreadLocalTracer::ThreadLocalTracer(const datadog::tracing::FinalizedTracerConfig& config,
                                             std::shared_ptr<AgentHTTPClient> http_client)
    : tracer(config), http_client(std::move(http_client)) {}

Tracer::ThreadLocalTracer::~ThreadLocalTracer() {
  tracer.reset();
  if (http_client != nullptr) {
    http_client->shutdown();
  }
}

Tracer::Tracer(const std::string& collector_cluster, const std::string& collector_reference_host,
               const datadog::tracing::TracerConfig& config,
               Upstream::ClusterManager& cluster_manager, Stats::Scope& scope,
               ThreadLocal::SlotAllocator& thread_local_slot_allocator, TimeSource& time_source,
               const std::string& service_name_override_tag)
    : tracer_stats_(makeTracerStats(scope)), service_name_override_tag_(service_name_override_tag),
      thread_local_slot_(
          ThreadLocal::TypedSlot<ThreadLocalTracer>::makeUnique(thread_local_slot_allocator)) {
  const bool allow_added_via_api = true;
  THROW_IF_NOT_OK_REF(Config::Utility::checkCluster("envoy.tracers.datadog", collector_cluster,
                                                    cluster_manager, allow_added_via_api)
                          .status());

  thread_local_slot_->set([&logger = ENVOY_LOGGER(), collector_cluster, collector_reference_host,
                           config, &tracer_stats = tracer_stats_, &cluster_manager,
                           &time_source](Event::Dispatcher& dispatcher) {
    return makeThreadLocalTracer(config, cluster_manager, collector_cluster,
                                 collector_reference_host, tracer_stats, dispatcher, logger,
                                 time_source);
  });
}

// Tracer::TracingDriver

Tracing::SpanPtr Tracer::startSpan(const Tracing::Config&, Tracing::TraceContext& trace_context,
                                   const StreamInfo::StreamInfo& stream_info,
                                   const std::string& operation_name,
                                   Tracing::Decision tracing_decision) {
  ThreadLocalTracer& thread_local_tracer = **thread_local_slot_;
  if (!thread_local_tracer.tracer) {
    return std::make_unique<Tracing::NullSpan>();
  }

  // The OpenTracing implementation ignored the `Tracing::Config` argument,
  // so we will as well.
  datadog::tracing::SpanConfig span_config;
  // The `operation_name` parameter to this function more closely matches
  // Datadog's concept of "resource name." Datadog's "span name," or "operation
  // name," instead describes the category of operation being performed, which
  // here we hard-code.
  span_config.name = "envoy.proxy";
  span_config.resource = operation_name;
  span_config.start = estimateTime(stream_info.startTime());

  TraceContextReader reader{trace_context};
  datadog::tracing::Span span =
      extractOrCreateSpan(*thread_local_tracer.tracer, span_config, reader);

  // If we did not extract a sampling decision, and if Envoy is telling us to
  // drop the trace, then we treat that as a "user drop" (manual override).
  //
  // If Envoy is telling us to keep the trace, then we leave it up to the
  // tracer's internal sampler (which might decide to drop the trace anyway).
  const bool use_local_decision = !span.trace_segment().sampling_decision().has_value();
  if (use_local_decision && !tracing_decision.traced) {
    // TODO(wbpcode): use USER_KEEP to indicate that the trace should be kept if the
    // Envoy is telling us to keep the trace.
    span.trace_segment().override_sampling_priority(
        int(datadog::tracing::SamplingPriority::USER_DROP));
  }

  return std::make_unique<Span>(std::move(span), use_local_decision, service_name_override_tag_);
}

datadog::tracing::Span Tracer::extractOrCreateSpan(datadog::tracing::Tracer& tracer,
                                                   const datadog::tracing::SpanConfig& span_config,
                                                   const datadog::tracing::DictReader& reader) {
  datadog::tracing::Expected<datadog::tracing::Span> maybe_span =
      tracer.extract_span(reader, span_config);
  if (datadog::tracing::Error* error = maybe_span.if_error()) {
    // We didn't extract a span. Either there's no span to extract, or an
    // error occurred during extraction.
    //
    // Either way, we're going to create a new root span, but if an error
    // occurred we're going to count it. Clients control the trace context
    // headers, so the error is only logged at debug level.
    if (error->code != datadog::tracing::Error::NO_SPAN_TO_EXTRACT) {
      tracer_stats_.extraction_errors_.inc();
      ENVOY_LOG(
          debug,
          "Unable to extract span context. Creating a new trace instead. Error [error {}]: {}",
          int(error->code), error->message);
    }

    return tracer.create_span(span_config);
  }

  return std::move(*maybe_span);
}

} // namespace Datadog
} // namespace Tracers
} // namespace Extensions
} // namespace Envoy
