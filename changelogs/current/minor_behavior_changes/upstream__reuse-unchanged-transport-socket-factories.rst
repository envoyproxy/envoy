A cluster update that changes only the cluster's :ref:`transport_socket_matches
<envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket_matches>` or endpoints now reuses
the previous cluster's transport socket factory for each named match whose ``transport_socket`` is
unchanged, instead of building a new one. A reused match keeps the certificate files and runtime
defaults it read when it was built. This behavior can be disabled by setting the runtime guard
``envoy.reloadable_features.reuse_unchanged_transport_socket_factories`` to ``false``.
