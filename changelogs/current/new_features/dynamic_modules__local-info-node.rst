Added ``envoy_dynamic_module_callback_get_local_info_node_name`` and
``envoy_dynamic_module_callback_get_local_info_node_cluster_name`` to read the id and cluster of the
server's node. The ``--service-node`` and ``--service-cluster`` options override the bootstrap's
node id and cluster, respectively.
They must be called on the main thread. The Rust SDK exposes them as ``get_local_info_node_name``
and ``get_local_info_node_cluster_name``.
