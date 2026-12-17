Added ``envoy_dynamic_module_on_lb_config_upstream_request_outcome`` for dynamic module load
balancers. A module that calls ``envoy_dynamic_module_callback_lb_config_enable_upstream_request_outcomes``
from ``envoy_dynamic_module_on_lb_config_new`` learns how each attempt of an upstream HTTP request to
a host of its cluster ended, with the host's response status if headers arrived and the time since
the request was sent. Only a cluster's own load balancing policy gets these reports, not the
child of another policy such as subset. This lets a module implement a latency-aware policy such as
Peak EWMA without a companion HTTP filter. The Rust SDK exposes them as
``EnvoyLbConfig::enable_upstream_request_outcomes`` and
``LoadBalancerConfig::on_upstream_request_outcome``.
