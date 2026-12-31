HTTP, gRPC, TCP, and Thrift active health checks of a host with more than one address (an endpoint
with :ref:`additional_addresses
<envoy_v3_api_field_config.endpoint.v3.Endpoint.additional_addresses>`, or a ``LOGICAL_DNS``
cluster whose hostname resolves to more than one address) now connect using :ref:`Happy Eyeballs
<arch_overview_happy_eyeballs>` over all of the host's addresses, ordered by the cluster's Happy
Eyeballs config and with any health check port override applied, instead of only the primary
address. Fallback applies only during connection establishment (connect failure or the 300ms
stagger delay), not on post-connect or application-level failures. Endpoints with an explicit
:ref:`health check address
<envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.address>`, UDP health checks, and
dynamic module health checks are unchanged. This behavior can be temporarily reverted by setting
runtime guard ``envoy.reloadable_features.health_check_happy_eyeballs`` to ``false``. TCP health
checks that send a PROXY protocol v1 header now send their first request once the connection is
established, so the header carries the addresses of the connection that succeeded, or ``UNKNOWN``
if that connection is not over IP.
