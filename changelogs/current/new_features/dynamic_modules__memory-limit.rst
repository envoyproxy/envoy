Added :ref:`memory_limit_bytes
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` to the
dynamic module configuration, a memory limit that Envoy passes to the module through the optional
``envoy_dynamic_module_on_program_set_memory_limit`` event hook on every load whose configuration
sets it, where the last accepted limit wins. A load fails and counts
``dynamic_modules.memory_limit_error`` when the module does not implement the hook or rejects the
limit, and ``dynamic_modules.memory.limit_bytes`` reports the limit of each module. In the Rust SDK,
the hook calls ``MemoryUsageSource::set_limit`` on the source that the module passed to
``memory::report_memory_usage``, which ``TrackingAllocator`` implements with
``TrackingAllocator::set_limit``.
In the C++ SDK, a module that links the ``memory_tracking`` library implements the hook, and a
refused allocation throws ``std::bad_alloc``, which fails the event hook that allocated instead of
aborting the process.
