Added a tracing span for the HTTP and gRPC calls made by :ref:`Wasm <config_wasm_runtime>` HTTP filters
(``proxy_http_call``, ``proxy_grpc_call`` and ``proxy_grpc_stream``). The span is a child of the active span of the
request, and the trace context is propagated to the upstream of the call.
This can be reverted by setting the runtime guard ``envoy.reloadable_features.wasm_trace_async_calls`` to ``false``.
