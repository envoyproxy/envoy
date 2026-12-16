Added support for single-level ``<prefix>/*`` glob collection subscriptions for non-``xdstp://``
resource names in Delta xDS. A subscription to ``<prefix>/*`` receives every resource named
``<prefix>/<id>`` (but not ``<prefix>/<sub>/<id>``), and Envoy tracks the versions of these
resources for reconnects, heartbeats and TTLs. A management server may list ``<prefix>/*`` in
``removed_resources`` to tell that no resource currently matches it. This behavior can be reverted
by setting the runtime guard ``envoy.restart_features.xds_prefix_glob_subscription`` to ``false``.
