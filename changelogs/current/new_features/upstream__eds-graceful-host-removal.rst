Added :ref:`graceful_host_removal
<envoy_v3_api_field_config.cluster.v3.Cluster.EdsClusterConfig.graceful_host_removal>` to EDS
cluster configuration to retain healthy hosts removed by service discovery while newly added
endpoints complete their initial active health checks, with cross-priority fallback,
locality-weighted load balancing support, and multi-priority update ordering.
