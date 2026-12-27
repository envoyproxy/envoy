Added support for single-level ``<prefix>/*`` glob collection subscriptions for non-``xdstp://``
resource names in Delta xDS, following xRFC TP4. A subscription to ``<prefix>/*`` receives every
resource named ``<prefix>/<id>`` (but not ``<prefix>/<sub>/<id>`` or ``<prefix>/``), and Envoy tracks
the versions of these resources for reconnects, heartbeats and TTLs. A management server lists
``<prefix>/*`` in ``removed_resources`` to tell that the collection is empty, which also removes
every resource held under it that is not subscribed to by its exact name. A response with a resource
whose name ends in ``/*`` is rejected, the empty-prefix glob ``/*`` is never subscribed to, and an
on-demand VHDS or ODCDS lookup of a name ending in ``/*`` (e.g. a ``Host: *`` request) is answered
as not found. This behavior can be reverted by setting the runtime guard
``envoy.restart_features.xds_prefix_glob_subscription`` to ``false``.
