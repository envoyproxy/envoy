Added :ref:`max_connections_per_node
<envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.max_connections_per_node>`
to the ``reverse_tunnel`` network filter, so each filter chain that sets ``enable_connection_limit``
can use its own per-node cap instead of the bootstrap extension's. Every filter chain on a worker
still shares the node's tunnel count.
