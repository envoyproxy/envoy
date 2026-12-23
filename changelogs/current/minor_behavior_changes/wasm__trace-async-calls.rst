Added a tracing span, enabled by default, for the HTTP and gRPC calls made by :ref:`Wasm <config_wasm_runtime>` HTTP filters
(``proxy_http_call`` and ``proxy_grpc_call``). The span is a child of the active span of the
request, and the trace context is propagated to the upstream of the call. For traced gRPC calls, the trace
context headers supplied by the plugin in the initial metadata are dropped when Envoy injects a header of the same
name, as they would duplicate it.
The span can be disabled with
:ref:`emit_client_span <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.emit_client_span>`, in which case the trace
context is still propagated. This can be reverted by setting the runtime guard
``envoy.reloadable_features.wasm_emit_client_span`` to ``false``.
