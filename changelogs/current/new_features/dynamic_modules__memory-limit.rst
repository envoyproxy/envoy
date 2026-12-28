Added :ref:`memory_limit_bytes
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` to the
dynamic module configuration. A module enforces the strictest limit that the configurations which
load it request, for as long as Envoy keeps them, and Envoy passes that limit to the module through
the optional ``envoy_dynamic_module_on_program_set_memory_limit`` event hook whenever it changes,
with 0 to remove the limit that it set. A load fails when the module does not implement the hook or
rejects a stricter limit, which ``dynamic_modules.memory_limit_error`` counts for an extension with a
factory context, and ``dynamic_modules.memory.limit_bytes`` reports the limit that Envoy applied
to each module. In the Rust SDK, the hook calls ``MemoryUsageSource::set_limit`` and
``MemoryUsageSource::remove_limit`` on the source that the module passed to
``memory::report_memory_usage``, which ``TrackingAllocator`` implements with
``TrackingAllocator::set_limit`` and ``TrackingAllocator::remove_limit``.
In the C++ SDK, a module that links the ``memory_tracking`` library implements the hook, and a
refused allocation throws ``std::bad_alloc``, which fails an event hook that does not catch it. The
C++ SDK now logs only the first, second, fourth and each later power of two ``std::bad_alloc`` that
the hooks of a module catch. A
refusal in a destructor, a ``noexcept`` function or a thread that the module owns terminates the
process, so such code does not allocate, or allocates only with a ``std::nothrow`` form and checks
for null. The library works on Linux in a module linked with ``-Wl,-Bsymbolic`` that links the C++
standard library and its C++ libraries statically, and every such module rejects a stricter limit
while one of them is loaded globally, as :ref:`the memory statistics
<arch_overview_dynamic_modules_stats>` describe.
