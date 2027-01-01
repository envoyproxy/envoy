Added :ref:`graceful_host_removal
<envoy_v3_api_field_config.cluster.v3.Cluster.EdsClusterConfig.graceful_host_removal>` to EDS
cluster configuration to retain healthy hosts removed by service discovery within a priority
while newly added endpoints in that priority complete their initial active health checks.
