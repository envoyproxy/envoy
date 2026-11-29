Added runtime guard ``envoy.reloadable_features.quic_client_prefer_mmsg_over_gro`` (default ``false``).
When enabled, QUIC client connections use ``recvmmsg()`` instead of ``UDP_GRO`` when ``recvmmsg()`` is
supported by the platform.
