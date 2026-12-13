A listener update or a hot restart that changes the
:ref:`ipv4_compat <envoy_v3_api_field_config.core.v3.SocketAddress.ipv4_compat>` of an IPv6 TCP
listener address ``::`` now opens new listen sockets when both the new and the earlier sockets use
``SO_REUSEPORT``. The kernel accepts ``IPV6_V6ONLY`` only before a socket binds, and Envoy used to
keep the sockets of the earlier listener, so the listener kept accepting or refusing IPv4
connections until the address got new sockets, such as at a cold restart. The new socket binds
beside the old one, new IPv6 connections keep reaching the old socket until it closes, and
connections still queued on it then are reset, which ``net.ipv4.tcp_migrate_req`` cannot prevent
since it moves them only to a socket of the same mode. A hot restart reads the mode of the parent's
socket, so when both sockets use ``SO_REUSEPORT`` it also opens new sockets for a listener whose
earlier update kept a socket of the other mode. Unless both sockets use ``SO_REUSEPORT``, which
:ref:`enable_reuse_port <envoy_v3_api_field_config.listener.v3.Listener.enable_reuse_port>` sets on
Linux, a new socket cannot bind while the old socket listens, so the listener keeps the old socket
and logs a warning. A listener update whose new socket cannot bind, such as when a socket of another
listener or process holds the port without ``SO_REUSEPORT``, is rejected and the earlier listener
keeps serving, while at a hot restart such a listener fails in the new process. A listener update
keeps the sockets of an address whose socket options set ``IPV6_V6ONLY``, since they decide its
mode. UDP listeners keep their sockets. This behavior can be temporarily reverted by setting runtime
guard ``envoy.reloadable_features.listener_socket_reuse_compares_v6only`` to ``false``.
