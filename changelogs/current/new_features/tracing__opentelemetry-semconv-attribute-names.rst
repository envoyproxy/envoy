Added :ref:`otel_semconv_stability_opt_in
<envoy_v3_api_field_config.trace.v3.OpenTelemetryConfig.otel_semconv_stability_opt_in>` to the
OpenTelemetry tracer. It emits span attributes under the OpenTelemetry HTTP semantic convention
names, such as ``user_agent.original`` and ``http.request.method``, in place of or in addition to
the legacy Envoy names.
