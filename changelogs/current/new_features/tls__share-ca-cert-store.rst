Added the runtime guard ``envoy.reloadable_features.share_tls_ca_store``, off by default. When enabled,
TLS contexts with identical trusted CA content and verification flags, and no separate CRL, share one
filled certificate store instead of each filling its own, which cuts the main-thread cost of building
many TLS contexts that trust the same CA bundle.
