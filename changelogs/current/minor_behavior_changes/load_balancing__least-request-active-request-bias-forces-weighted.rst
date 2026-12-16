The least request load balancer now selects hosts using the dynamic weights
``load_balancing_weight / (active_requests + 1)^active_request_bias`` whenever
:ref:`active_request_bias
<envoy_v3_api_field_extensions.load_balancing_policies.least_request.v3.LeastRequest.active_request_bias>`
is explicitly configured, including when all host weights are equal. Previously the bias was
silently ignored when all host weights were equal and hosts were selected using the configured
:ref:`selection_method
<envoy_v3_api_field_extensions.load_balancing_policies.least_request.v3.LeastRequest.selection_method>`.
This applies even if ``active_request_bias`` is explicitly set to its default value of 1.0, and in
that case ``selection_method`` and ``choice_count`` are no longer used. Clusters that do not set
``active_request_bias`` are unaffected and still fall back to ``selection_method`` when all host
weights are equal. This behavior can be reverted by setting
``envoy.reloadable_features.least_request_lb_active_request_bias_forces_weighted`` to ``false``.
Like the bias value itself, the runtime guard is only read when a host set changes, so reverting
takes effect on the next host set update.
