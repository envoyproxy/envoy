A listener update or a hot restart that only changes the ``ipv4_compat`` of an IPv6 TCP listener
address now opens new listen sockets. The kernel sets ``IPV6_V6ONLY`` only before a socket binds,
and Envoy used to keep the sockets of the earlier listener, so the listener kept accepting or
refusing IPv4 connections until Envoy restarted cold. With ``SO_REUSEPORT`` the new socket binds
beside the old one, and connections still queued on the old socket when it closes are reset.
Without ``SO_REUSEPORT`` a new socket cannot bind while the old socket listens, so such a listener
update is now rejected as a duplicate address, and a hot restart keeps the parent's socket and logs
a warning. UDP listeners keep their sockets. This behavior can be reverted by setting the runtime
guard ``envoy.reloadable_features.listener_socket_reuse_compares_v6only`` to ``false``.
