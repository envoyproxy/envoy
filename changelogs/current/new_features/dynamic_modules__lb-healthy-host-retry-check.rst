Added ``envoy_dynamic_module_callback_lb_context_should_select_another_healthy_host`` for dynamic
module load balancing policies. It checks whether a retry should skip a host given by its index
within the healthy hosts, the index ``envoy_dynamic_module_on_lb_choose_host`` returns, while
``envoy_dynamic_module_callback_lb_context_should_select_another_host`` takes an index within all
hosts. The Rust SDK exposes it as ``EnvoyLoadBalancer::context_should_select_another_healthy_host``.
