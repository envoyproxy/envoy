Added the runtime guard ``envoy.reloadable_features.vhds_initial_placeholder_subscription``,
default ``false``. When set to ``true``, VHDS starts its Delta xDS subscription with the
``<route_config_name>/-`` placeholder resource (or ``-`` when the route configuration name is empty)
instead of the legacy empty wildcard subscription. The management server can answer it by listing
the placeholder in ``removed_resources``, which completes the initial VHDS fetch.
