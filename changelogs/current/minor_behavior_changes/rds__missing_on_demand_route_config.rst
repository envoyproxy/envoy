A request for an on-demand scoped route configuration that the server has removed, on a subscription
that is still held, for example by an eager scope sharing the route configuration, is now told at
once that it is missing instead of waiting until the stream times out. With the runtime guard
``envoy.reloadable_features.srds_missing_route_config_cache`` set to ``true`` (off by default), the
subscription for a route configuration that never arrived is also kept, and later requests are
answered at once until the server sends it. Keeping the subscription is only useful with delta xDS,
where the server can report that a route configuration does not exist.
