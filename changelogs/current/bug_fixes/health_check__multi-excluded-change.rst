Fixed a bug where, with more than one :ref:`health check
<envoy_v3_api_field_config.cluster.v3.Cluster.health_checks>` on a cluster, a change in whether a host
was excluded through
:ref:`x-envoy-immediate-health-check-fail <config_http_filters_router_x-envoy-immediate-health-check-fail>`
did not update the cluster's host sets when the host's health did not change too, for example when
another health check was already failing the host.
