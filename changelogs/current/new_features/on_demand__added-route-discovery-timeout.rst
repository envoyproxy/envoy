Added :ref:`route_discovery_timeout
<envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.route_discovery_timeout>` to the
:ref:`on demand filter <config_http_filters_on_demand>`. If set, a request that waits longer than this for
on-demand VHDS or S/RDS route discovery is resumed as if the route was not found (a ``404``) instead of waiting
until the management server answers. The timeout is reported in the new ``route_discovery_timeout`` stat and in the
``timeout`` value of the ``route_status`` filter state field. Requests for the same virtual host (or scope) that wait
at the same time share the timeout of the first one, as for on-demand CDS. It is unset by default, which keeps the
previous behavior.
