Added :ref:`pending_rq_timeout
<envoy_v3_api_field_config.cluster.v3.Cluster.QueuingPolicies.pending_rq_timeout>` to bound how
long a request may wait in a cluster's connection pool queue for a connection. It must be greater
than the cluster's ``connect_timeout``. A request still waiting when it passes is failed with a
``connection timeout`` reset, which the router may retry and which is not reported to outlier
detection, and is counted in the new ``upstream_rq_pending_timeout`` cluster statistic. If not set,
there is no bound, as before.
