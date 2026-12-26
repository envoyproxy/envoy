Added support for server-initiated bidirectional WebTransport streams on upstream HTTP/3
connections. When the ``envoy.reloadable_features.quic_support_web_transport`` runtime feature is
enabled, a stream which the upstream opens within a WebTransport session is bridged to a stream
opened toward the downstream client, matching the existing handling of server-initiated
unidirectional WebTransport streams.
