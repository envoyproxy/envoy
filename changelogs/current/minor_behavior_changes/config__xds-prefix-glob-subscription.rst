In Delta xDS, a non-``xdstp://`` resource name ending in ``/*`` is now a single-level glob
collection rather than a plain resource name. A configured name like ``foo/*`` now subscribes to
every resource named ``foo/<id>`` instead of a single resource, and a response with a resource
whose name ends in ``/*``, which was accepted before, is now rejected. The empty-prefix glob ``/*``
is never subscribed to, and an on-demand VHDS or ODCDS lookup of a name ending in ``/*`` (e.g. a
``Host: *`` request) is answered as not found. This adds support for ``<prefix>/*`` glob collection
subscriptions, following the xRFC TP4 proposal: a subscription to ``<prefix>/*`` receives every
resource named ``<prefix>/<id>`` (but not ``<prefix>/<sub>/<id>`` or ``<prefix>/``), and Envoy
tracks the versions of these resources for reconnects, heartbeats and TTLs. A management server
lists ``<prefix>/*`` in ``removed_resources`` to tell that the collection is empty, which also
removes every resource held under it that is not subscribed to by its exact name. See
:ref:`glob collection subscriptions <xds_protocol_delta_prefix_glob>`. This behavior can be
reverted by setting the runtime guard ``envoy.restart_features.xds_prefix_glob_subscription`` to
``false`` at startup.
