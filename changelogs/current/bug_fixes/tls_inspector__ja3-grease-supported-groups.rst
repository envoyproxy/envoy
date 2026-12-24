The ``JA3`` fingerprint now leaves out GREASE values in the supported groups (elliptic curves) of the ClientHello, as it
already did for cipher suites and extensions and as the ``JA3`` reference implementation does. Clients that send a
random GREASE group therefore get a stable fingerprint. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.ja3_filter_grease_supported_groups`` to ``false``.
