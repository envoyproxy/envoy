.. _config_wasm_runtime:

Wasm runtime
============

The following runtimes are supported by Envoy:

.. csv-table::
  :header: Name, Description
  :widths: 1, 2

  envoy.wasm.runtime.v8, "`V8 <https://v8.dev>`_-based runtime"
  envoy.wasm.runtime.wamr, "`WAMR <https://github.com/bytecodealliance/wasm-micro-runtime>`_ runtime"
  envoy.wasm.runtime.wasmtime, "`Wasmtime <https://github.com/bytecodealliance/wasmtime>`_ runtime"
  envoy.wasm.runtime.null, "Compiled modules linked into Envoy"

WAMR(WASM-Micro-Runtime), Wasmtime runtime is not included in Envoy release image by default.

Wasm runtime emits the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  wasm.<runtime>.created, Counter, Total number of execution instances created
  wasm.<runtime>.active, Gauge, Number of active execution instances
  wasm.<runtime>.crashed, Counter, "Total number of execution instances that failed with a runtime error, for example a panic or a trap in the plugin. Each instance is counted once. A failed instance is reloaded only with the ``FAIL_RELOAD`` failure policy"
  wasm.<runtime>.memory_size, Gauge, "Total linear memory size in bytes of all active execution instances. Wasm linear memory never shrinks, so an instance's share only drops when it is destroyed. Not reported for the ``null`` runtime"
  wasm.wasm_vm_count, Gauge, "Process-wide number of active Wasm VMs, across every runtime"

Each Wasm plugin also emits the following statistics, where ``<name>`` is the plugin
:ref:`name <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.name>`:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  wasm.<name>.vm_reload_backoff, Counter, "Number of reloads of a failed execution instance skipped because of the reload backoff, with the ``FAIL_RELOAD`` failure policy"
  wasm.<name>.vm_reload_success, Counter, "Number of successful reloads of a failed execution instance, with the ``FAIL_RELOAD`` failure policy"
  wasm.<name>.vm_reload_failure, Counter, "Number of failed reloads of a failed execution instance, with the ``FAIL_RELOAD`` failure policy"
  wasm.<name>.vm_memory_size, Gauge, "Sum of the linear memory size in bytes of the per-worker execution instances serving the plugin. Not reported for the ``null`` runtime"

Each worker thread runs its own execution instance of a plugin, with its own linear memory, so the
instances of a plugin on different workers can have different sizes. ``wasm.<name>.vm_memory_size``
adds up the instances of all workers, each sampled the last time the plugin was used on that worker
(e.g. for a request). Plugins with the same
:ref:`vm_config <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.vm_config>` share their
instances, so each of them reports the full size of the shared instances, and the sum over plugins
can exceed ``wasm.<runtime>.memory_size``. ``wasm.<runtime>.memory_size`` counts every instance
once, including the ones that serve no requests, and is the total memory used by the runtime.

Tracing of HTTP and gRPC calls
------------------------------

When tracing is enabled for a request, the HTTP and gRPC calls that an HTTP Wasm filter makes while
processing it (``proxy_http_call``, ``proxy_grpc_call`` and ``proxy_grpc_stream``) are traced. Each call
creates an egress span, named ``async <cluster> egress`` for HTTP calls and
``async <service>.<method> egress`` for gRPC calls, as a child of the active span of the request. The trace
context is also injected in the headers of the call, so that the upstream can continue the trace. Calls made
outside of a request, for example from the root context, are not traced.

For traced HTTP calls, the trace context headers (for example ``traceparent`` or ``x-b3-traceid``) supplied by the
plugin are dropped, as they could conflict with the ones injected by Envoy. For traced gRPC calls and streams, the
trace context headers supplied by the plugin in the initial metadata are dropped when Envoy injects headers of the
same propagation format. Any other headers or initial metadata supplied by the plugin are preserved.

Calls are not traced if
:ref:`no_context_propagation <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.Tracing.no_context_propagation>`
is set for the request, as the trace context would be propagated otherwise.

The span can be disabled with
:ref:`emit_client_span <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.emit_client_span>`, in which case
the span is not exported but the trace context is still propagated.

.. note::

  The span is suppressed by marking it as not sampled. With tracers that store the sampling decision for the
  whole trace rather than per span, such as the Datadog tracer, this also changes the sampling decision of the
  rest of the trace. Do not disable the span with such tracers if the request trace must still be exported.

Tracing of these calls can be reverted altogether with the runtime flag
``envoy.reloadable_features.wasm_emit_client_span``.
