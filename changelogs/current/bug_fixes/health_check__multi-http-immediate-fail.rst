Fixed a bug where, with more than one :ref:`health check
<envoy_v3_api_field_config.cluster.v3.Cluster.health_checks>` on a cluster, an
:ref:`x-envoy-immediate-health-check-fail <config_http_filters_router_x-envoy-immediate-health-check-fail>`
header in the response to an HTTP health check did not exclude the host from load balancing.
