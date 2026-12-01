Added :ref:`honor_parent_sampling_decision
<envoy_v3_api_field_config.trace.v3.OpenTelemetryConfig.honor_parent_sampling_decision>` to the
OpenTelemetry tracer. When enabled, a request that Envoy did not select only because of
``random_sampling`` is sampled if its parent span context (such as ``traceparent``) is sampled and
the configured sampler, if any, also samples it. This setting never samples a request whose parent
span context is not sampled.
Requests rejected by ``overall_sampling`` or by ``client_sampling``, and requests without a usable
request ID, are still not sampled. The default keeps the existing behavior.
