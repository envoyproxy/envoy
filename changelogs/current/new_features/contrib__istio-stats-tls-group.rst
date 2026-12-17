Added the ``connection_tls_group`` and ``upstream_tls_group`` tags to Istio standard metrics.
They report negotiated TLS key exchange groups such as ``X25519MLKEM768`` for the connection
being measured and for the waypoint's upstream, respectively. Both default to ``unknown``.
TCP metrics that need the upstream group wait until the upstream connects or the connection closes.
