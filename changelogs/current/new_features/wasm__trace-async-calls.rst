:ref:`Wasm <config_wasm_runtime>` HTTP filters can now create a tracing span for the HTTP and gRPC calls they make
(``proxy_http_call``, ``proxy_grpc_call`` and ``proxy_grpc_stream``). The span is a child of the active span of the
request, and the trace context is propagated to the upstream of the call. This is disabled by default and can be enabled
with :ref:`emit_async_call_spans <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.emit_async_call_spans>`.
