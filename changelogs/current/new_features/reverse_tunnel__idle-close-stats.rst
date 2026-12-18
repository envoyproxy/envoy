The upstream reverse-tunnel socket interface
(``envoy.bootstrap.reverse_tunnel.upstream_socket_interface``) now counts the idle tunnels it closes
by reason, in the ``<stat_prefix>.idle_close.idle_peer_close``, ``idle_read_error``,
``idle_ping_write_failure``, ``idle_ping_timeout`` and ``idle_unexpected_data`` counters. See
:ref:`idle close statistics <config_reverse_tunnel_idle_close_stats>`.
