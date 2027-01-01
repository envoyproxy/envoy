Added :ref:`prefix_rewrite <envoy_v3_api_field_config.route.v3.WeightedCluster.ClusterWeight.prefix_rewrite>`
and :ref:`regex_rewrite <envoy_v3_api_field_config.route.v3.WeightedCluster.ClusterWeight.regex_rewrite>`
to weighted clusters. A cluster's rewrite takes precedence over the route's rewrite, even when the
cluster's regex does not match. Clusters without a rewrite inherit the route's rewrite. Retries
retain the path from the initial attempt even if the selected cluster changes.
