Added :ref:`max_in_memory_bytes
<envoy_v3_api_field_extensions.filters.http.ai_protocol_manager.v3.RequestParsingLimits.max_in_memory_bytes>`
to the :ref:`AI Protocol Manager filter <config_http_filters_ai_protocol_manager>` (alpha), allowing
deployments to lower the request-body in-memory spill threshold and ingest back-pressure watermark
independently of the stream's decoder buffer limit.
