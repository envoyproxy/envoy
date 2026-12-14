Added the :ref:`/dynamic_modules <operations_admin_interface_dynamic_modules>` admin endpoint, which
lists every loaded dynamic module as JSON with its name, file path, whether it is linked statically,
the number of loads that hold it, the ABI version that its ``envoy_dynamic_module_on_program_init``
returned, the ``do_not_close`` and ``load_globally`` of the load that opened it, and, for a module
that implements ``envoy_dynamic_module_on_program_get_memory_usage``, its reserved bytes, refused
allocations and the memory limit that Envoy applied to it.
