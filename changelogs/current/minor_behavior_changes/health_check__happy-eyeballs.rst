Active health checks of an endpoint with :ref:`additional_addresses
<envoy_v3_api_field_config.endpoint.v3.Endpoint.additional_addresses>` now connect using Happy
Eyeballs over all of the endpoint's addresses, ordered by the cluster's Happy Eyeballs config and
with any health check port override applied, instead of only the primary address. Endpoints with an
explicit :ref:`health check address
<envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.address>` and UDP health checks
are unchanged. This behavior can be temporarily reverted by setting runtime guard
``envoy.reloadable_features.health_check_happy_eyeballs`` to ``false``. TCP health checks that send
a PROXY protocol v1 header now send their first request once the connection is established, so the
header carries the addresses of the connection that succeeded.
