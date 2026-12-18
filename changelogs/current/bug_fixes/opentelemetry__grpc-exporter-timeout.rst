Fixed the OpenTelemetry gRPC :ref:`stat sink
<envoy_v3_api_msg_extensions.stat_sinks.open_telemetry.v3.SinkConfig>` and :ref:`tracer
<envoy_v3_api_msg_config.trace.v3.OpenTelemetryConfig>` exporters to honor
:ref:`grpc_service.timeout <envoy_v3_api_field_config.core.v3.GrpcService.timeout>` on export RPCs.
