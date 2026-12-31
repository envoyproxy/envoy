Requests waiting for an on-demand scoped route configuration that the server reports as missing are
now told that it is missing, instead of being resumed as if it had been discovered. A removal the
server has reported also answers later requests on a subscription that is still held, for example by
an eager scope sharing the route configuration, instead of leaving them waiting. Setting the runtime
guard ``envoy.reloadable_features.srds_missing_route_config_cache`` to ``true`` (off by default)
keeps the subscription for a route configuration that never arrived, and answers later requests
immediately until the server sends it. Removals, and so the cache, require delta xDS.
