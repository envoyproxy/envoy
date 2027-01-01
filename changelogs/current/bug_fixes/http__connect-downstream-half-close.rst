Fixed CONNECT termination in the HTTP connection manager dropping the upstream response when an
HTTP/1.1 downstream half-closes the TCP connection. The downstream FIN is now propagated as the end
of the CONNECT request, matching TCP proxy half-close behavior. This behavior can be reverted by
setting ``envoy.reloadable_features.http1_connect_downstream_half_close`` to ``false``.
