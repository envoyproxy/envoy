The dynamic module runtime getters, such as ``envoy_dynamic_module_callback_get_runtime_int``, now
read the configured runtime on Envoy's worker threads as well as on the main thread, including RTDS
and ``/runtime_modify`` updates. They previously returned the caller's default on every worker thread.
A thread a module starts itself still gets the default.
