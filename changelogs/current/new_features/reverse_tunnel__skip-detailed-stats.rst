Added :ref:`skip_detailed_stats
<envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.skip_detailed_stats>`
to the ``reverse_tunnel`` network filter. Tunnels it accepts create no per-node, per-cluster or
per-tenant gauges even when ``enable_detailed_stats`` is set on the upstream socket interface
bootstrap extension, and are left out of the reachable-node entries on admin ``/clusters``.
