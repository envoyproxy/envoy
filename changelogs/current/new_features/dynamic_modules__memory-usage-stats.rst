Added the optional ``envoy_dynamic_module_on_program_get_memory_usage`` event hook, through which a
dynamic module reports its memory in an ``envoy_dynamic_module_type_memory_usage``, the bytes that
it has reserved for its allocations and the allocations that its memory limit refused. Envoy
reports them for every loaded module, whichever extension loads it, in the
``dynamic_modules.memory.reserved_bytes`` gauge and the ``dynamic_modules.memory.refused_allocations``
counter, tagged with ``module_name``, which is the configured ``name`` of the module or else its file
name, and refreshed at the bootstrap ``stats_flush_interval``. In the Rust SDK, a module passes any
``MemoryUsageSource``, such as its ``TrackingAllocator``, to ``memory::report_memory_usage``. In the
Go SDK, a module imports the ``memory`` package to report the memory that its Go runtime holds,
including the free heap that the runtime keeps in reserve until it returns it to the operating
system. The dynamic modules TLS certificate validator now rejects a remote module source before
loading, so it no longer loads a cached remote module, which its configuration never supported.
