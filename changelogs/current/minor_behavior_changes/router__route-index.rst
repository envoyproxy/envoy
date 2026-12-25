Virtual hosts with 8 or more ``routes`` now index their case-sensitive ``prefix`` and ``path`` routes
when the configuration loads, so a request skips the routes whose path cannot match. Routes are still
matched in order and route selection is unchanged. This behavior can be temporarily reverted by
setting the runtime guard ``envoy.reloadable_features.route_index`` to ``false`` before the route
configuration is loaded.
