A listener update or a hot restart that only changes the ``ipv4_compat`` of an IPv6 TCP listener
address ``::`` now opens new listen sockets when both the new and the earlier sockets use
``SO_REUSEPORT``. The kernel accepts ``IPV6_V6ONLY`` only before a socket binds, and Envoy used to keep
the sockets of the earlier listener, so the listener kept accepting or refusing IPv4 connections
until Envoy restarted cold. The new socket binds beside the old one, and connections still queued on
the old socket when it closes are reset, since ``net.ipv4.tcp_migrate_req`` moves them only to a
socket of the same mode. Without ``SO_REUSEPORT`` a new socket cannot bind while the
old socket listens, so the listener keeps the old socket and logs a warning. UDP listeners keep their
sockets. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.listener_socket_reuse_compares_v6only`` to ``false``.
