QUIC (HTTP/3) connections now update the TLS handshake statistics of their
:ref:`listener <config_listener_stats_tls>` and :ref:`cluster <config_cluster_manager_cluster_stats_tls>`
(``ssl.handshake``, ``ssl.session_reused``, ``ssl.no_certificate``, ``ssl.ciphers.*``,
``ssl.curves.*``, ``ssl.hello_retry_requests.*``, ``ssl.sigalgs.*`` and ``ssl.versions.*``), like
TCP TLS connections do.
Previously these statistics only counted TCP TLS connections. This behavior can be reverted by
setting runtime guard ``envoy.reloadable_features.quic_tls_handshake_stats`` to ``false``.
