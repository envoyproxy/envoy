EDS clusters now keep endpoints that share an address with an earlier endpoint of the same
``ClusterLoadAssignment`` as separate hosts when they select a different
:ref:`transport socket match <envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket_matches>`.
Previously only the first endpoint was used, so for example two endpoints for the same backend
with different upstream TLS client certificates both used the first certificate. Ring hash and
Maglev load balancers hash such hosts by their address and transport socket match name, unless they
have an ``envoy.lb`` ``hash_key``. A host of a dynamic cluster whose endpoint now selects a
different transport socket is replaced instead of updated in place, which drains its connections,
so they don't keep using the old transport socket settings. LEDS resources are ordered by name
when assigning shared-address host identities. When a surviving endpoint changes identity, its
old host is removed even if active health checking would otherwise retain it. This behavior can be reverted by
setting the runtime guard ``envoy.reloadable_features.eds_distinct_hosts_per_transport_socket`` to
``false``. Endpoints that are still dropped as duplicates are now counted in the new
``update_duplicate_host`` :ref:`cluster statistic <config_cluster_manager_cluster_stats>` and
logged.
