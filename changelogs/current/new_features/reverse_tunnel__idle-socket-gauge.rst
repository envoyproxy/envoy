The upstream reverse tunnel socket interface
(``envoy.bootstrap.reverse_tunnel.upstream_socket_interface``) now keeps a per-worker gauge of each
cluster's idle tunnels, ``<stat_prefix>.<worker>.idle.cluster.<cluster>``, when
``enable_detailed_stats`` is set. A request can only take an idle tunnel of its own worker, so the
gauge shows which worker runs out of a cluster's tunnels while others still hold some. See
:ref:`idle socket statistics <config_reverse_tunnel_idle_socket_stats>`.
