dynamic modules: added ``envoy_dynamic_module_callback_lb_get_healthy_host_stat`` to the load balancer ABI, allowing
modules to directly inspect per-host counters and gauges for healthy hosts, with corresponding Rust SDK support.
