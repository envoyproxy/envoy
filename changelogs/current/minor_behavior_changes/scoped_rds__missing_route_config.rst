Requests waiting for an on-demand scoped route configuration that the server reports as missing now
continue without recreating the stream, instead of being resumed as if it had been discovered.
Setting the runtime guard ``envoy.reloadable_features.srds_missing_route_config_cache`` to ``true``
(off by default) also keeps the subscription, and answers later requests immediately until the server
sends the route configuration.
