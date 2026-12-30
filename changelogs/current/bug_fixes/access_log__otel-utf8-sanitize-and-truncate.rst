Fixed the OpenTelemetry access logger to sanitize formatted ``body`` and ``attributes`` string
values to valid UTF-8, replacing invalid bytes with ``!``. Previously, invalid UTF-8 could produce
OTLP export requests that backends reject. Also added
:ref:`max_formatted_value_length
<envoy_v3_api_field_extensions.access_loggers.open_telemetry.v3.OpenTelemetryAccessLogConfig.max_formatted_value_length>`
to truncate formatted string values at a UTF-8 codepoint boundary, so a single oversized request
cannot push an export batch over backend size limits. Truncation is disabled by default.
