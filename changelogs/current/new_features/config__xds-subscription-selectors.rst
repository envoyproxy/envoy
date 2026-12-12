Added :ref:`enable_xds_subscription_selectors
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_xds_subscription_selectors>`
to enable Envoy's xDS subscription selector extension (``-``, ``<prefix>/-``,
``*``, and ``<prefix>/*``) for non-``xdstp://`` xDS subscriptions, advertise
``envoy.config.xds_subscription_selectors`` in ``node.client_features``, and start
VHDS subscriptions with ``<route_config_name>/-``. When enabled, Envoy never uses the legacy
wildcard for any resource type: ``*`` is always sent explicitly, and a SotW request with no
interest lists ``-``. Requires the ``envoy.reloadable_features.unified_mux`` runtime feature.
