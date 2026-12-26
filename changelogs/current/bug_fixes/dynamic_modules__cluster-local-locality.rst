Fixed zone aware routing for the hosts of a dynamic module cluster
(``envoy.clusters.dynamic_modules``). The cluster never marked Envoy's own locality in its
per-locality host lists, so ``ROUND_ROBIN``, ``LEAST_REQUEST`` and ``RANDOM`` never preferred local
hosts and could send every request to one zone. The cluster now puts the local locality first and
sorts the others, as EDS does, so a new locality can shift the index of the others for a module that
reads localities by index. Zone aware routing of other clusters now also works when a dynamic module
cluster is the
:ref:`local cluster <envoy_v3_api_field_config.bootstrap.v3.ClusterManager.local_cluster_name>`.
Adding hosts to that cluster at a priority above 0 now fails, since zone aware routing supports only
priority 0 there.
