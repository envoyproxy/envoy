Added support for server-initiated bidirectional WebTransport streams on upstream HTTP/3
connections. When the ``envoy.reloadable_features.quic_support_web_transport`` runtime feature is
enabled, a stream which the upstream opens within a WebTransport session is bridged to a stream
opened toward the downstream client (matching server-initiated unidirectional WebTransport streams),
server-initiated bidirectional streams on established sessions continue to be accepted after an
upstream ``GOAWAY``, and streams opened by an upstream when there is no downstream WebTransport
session are refused with ``STOP_SENDING`` (and a stream reset for bidirectional streams).
