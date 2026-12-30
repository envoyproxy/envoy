:ref:`On-demand VHDS and on-demand CDS <config_http_filters_on_demand>` no longer request a virtual
host or cluster name that is the wildcard ``*`` or a glob, such as the alias built from a ``Host``
of ``*`` or a cluster header value that ends in ``/*``. For an ``xdstp://`` name the check reads the
percent-decoded id, so an id of ``*`` or one that ends in ``/*`` after decoding, such as ``ns/%2a``,
is refused too. Such a request is answered as if the virtual host or cluster were not found, and no
subscription is sent to the server. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.on_demand_reject_globs`` to ``false``.
