Added the optional ``envoy_dynamic_module_on_program_get_memory_usage`` event hook, through which a
dynamic module reports its memory in an ``envoy_dynamic_module_type_memory_usage``, the bytes that
it counts against its memory limit and the allocations that the limit refused. Envoy reports them
for every loaded module in the ``dynamic_modules.memory.allocated_bytes`` gauge and the
``dynamic_modules.memory.refused_allocations`` counter, tagged with ``module_name`` and refreshed at
the stats flush interval. In the Rust SDK, a module that passes its ``TrackingAllocator`` to
``memory::report_memory_usage`` reports the bytes that the allocator checks against its limit and
the allocations that the limit refused. In the Go SDK, a module that imports the ``memory`` package
exports ``envoy_dynamic_module_on_program_get_memory_usage``, which reports the objects on the Go
heap and the goroutine stacks of the module, read from ``runtime/metrics``, and no refused
allocations.
