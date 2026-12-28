Updated ``envoy.router.cluster_specifier_plugin.matcher`` to enforce match-tree validation errors
at configuration load time, implement ``validateClusters()`` so unknown configured cluster names
are rejected when route ``validate_clusters`` is enabled (including the default ``true`` for
static inline route configurations), and clear the previously matched cluster name when
``refreshRouteCluster()`` finds no matching branch (for example, during
``refresh_cluster_on_retry``).
