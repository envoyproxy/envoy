Sanitize formatted string values and :ref:`custom_tags
<envoy_v3_api_field_extensions.access_loggers.open_telemetry.v3.OpenTelemetryAccessLogConfig.custom_tags>`
in the OpenTelemetry access loggers (both the gRPC and HTTP variants) so that invalid UTF-8 bytes
(for example from raw request headers, HTTP/2 paths, or length-truncated multi-byte UTF-8 values)
are replaced with ``!`` instead of emitting structurally invalid protobuf ``string_value`` fields
that cause OTLP receivers to reject the entire export batch. This behavioral change can be
temporarily reverted by setting runtime guard
``envoy.reloadable_features.otel_access_log_sanitize_utf8`` to ``false``.
