Added the ``loop_cpu_time`` dispatcher :ref:`statistic <operations_performance>`, the CPU time a
thread used within each event loop duration, recorded beside ``loop_duration_us`` when
:ref:`enable_dispatcher_stats <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_dispatcher_stats>`
is true. It reads the thread CPU clock twice per loop iteration, so it is off by default and is
enabled by setting the restart feature ``envoy.restart_features.dispatcher_loop_cpu_time`` to true
at startup.
