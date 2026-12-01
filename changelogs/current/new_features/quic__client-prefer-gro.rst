Added :ref:`client_prefer_gro <envoy_v3_api_field_config.core.v3.QuicProtocolOptions.client_prefer_gro>`
to configure whether QUIC client connections prefer UDP GRO (default ``true``) or skip UDP GRO and
fall back to ``recvmmsg()`` when supported, or ``recvmsg()`` otherwise.
