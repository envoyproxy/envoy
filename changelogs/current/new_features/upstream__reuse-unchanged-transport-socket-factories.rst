A cluster update now reuses the previous cluster's transport socket factory for each :ref:`transport_socket_matches
<envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket_matches>` entry whose name and
``transport_socket`` are unchanged, instead of building a new factory for every match. This makes
updating a cluster with many matches cost proportional to the matches that changed. This behavior
is enabled by default and can be disabled by setting the runtime guard
``envoy.reloadable_features.reuse_unchanged_transport_socket_factories`` to ``false``.
