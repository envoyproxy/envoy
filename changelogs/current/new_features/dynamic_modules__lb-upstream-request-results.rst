Added ``envoy_dynamic_module_on_lb_config_upstream_request_result`` for dynamic module load
balancers. A module that calls ``envoy_dynamic_module_callback_lb_config_enable_upstream_request_results``
from ``envoy_dynamic_module_on_lb_config_new`` learns how each attempt of an HTTP request to a host
of its cluster went, with the status of the host's final response headers if they arrived and the
time from when the codec took the whole request until they arrived or the attempt ended. Only a
cluster's own load balancing policy gets these reports, not the child of another policy such as
subset. This lets a module implement a latency-aware policy such as Peak EWMA without a companion
HTTP filter. The Rust SDK exposes them as ``EnvoyLbConfig::enable_upstream_request_results`` and
``LoadBalancerConfig::on_upstream_request_result``.
