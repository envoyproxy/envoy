The per-cluster transport socket match counter is renamed from
``cluster.<name>.<match_name>.total_match_count`` to
``cluster.<name>.transport_socket.<match_name>.match_total``, and the match name is now extracted
as the ``envoy.transport_socket_match`` tag, so all matches of a cluster share one metric name. In
Prometheus, for example, ``envoy_cluster_<match_name>_total_match_count`` becomes
``envoy_cluster_transport_socket_match_total{envoy_transport_socket_match="<match_name>"}``. When
``envoy.restart_features.enable_stats_explicit_tags`` is ``false``, the tag comes from the default
tag rules, so with
:ref:`use_all_default_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.use_all_default_tags>`
set to ``false`` it is only extracted once
:ref:`stats_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.stats_tags>` lists
``envoy.transport_socket_match``; until then each match keeps its own metric name. See
:ref:`transport socket match statistics <config_cluster_manager_cluster_stats_transport_socket_match>`.
This behavior can be reverted by setting the restart runtime guard
``envoy.restart_features.transport_socket_match_stats`` to ``false`` in a runtime layer present at
startup.
