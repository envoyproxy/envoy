TLS contexts with identical trusted CA content and verification flags, and no separate CRL, now share
one filled certificate store instead of each filling its own, which cuts the main-thread cost of
building many TLS contexts that trust the same CA bundle. This behavior can be disabled by setting
the runtime guard ``envoy.reloadable_features.share_tls_ca_store`` to ``false``.
