Added reloadable runtime guard
``envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map`` (disabled by
default). When enabled, both ``envoy_grpc`` and ``google_grpc`` async clients treat outgoing
``-bin`` metadata values in ``Http::HeaderMap`` (from
:ref:`GrpcService.initial_metadata <envoy_v3_api_field_config.core.v3.GrpcService.initial_metadata>`,
tracer context injection, and ``onCreateInitialMetadata``) as already Base64-encoded, matching
``Http::HeaderMap`` elsewhere in Envoy: ``envoy_grpc`` sends them directly without re-encoding and
``google_grpc`` Base64-decodes them at the libgrpc boundary (trimming HTTP optional whitespace
around commas when comma-delimited) before calling ``grpc::ClientContext::AddMetadata``. This
prevents double Base64-encoding of tracer-injected ``-bin`` headers such as ``grpc-trace-bin``.
