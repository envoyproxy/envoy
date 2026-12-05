Added :ref:`enable_ja3_fingerprinting
<envoy_v3_api_field_extensions.transport_sockets.quic.v3.QuicDownstreamTransport.enable_ja3_fingerprinting>`
and :ref:`enable_ja4_fingerprinting
<envoy_v3_api_field_extensions.transport_sockets.quic.v3.QuicDownstreamTransport.enable_ja4_fingerprinting>`
to the downstream QUIC transport socket. They compute the ``JA3`` and ``JA4`` fingerprints from the TLS ClientHello of
the QUIC handshake, as the TLS inspector listener filter does for TCP connections, so ``%TLS_JA3_FINGERPRINT%``,
``%TLS_JA4_FINGERPRINT%`` and filters now see them on HTTP/3 connections too. ``JA4`` fingerprints of QUIC connections
start with ``q``.
