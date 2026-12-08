Outlier detection now counts one locally originated failure when an upstream connection closes with
several requests in flight, instead of one per request the close resets. Other reset reasons still
count per request. In split mode the next connection's first successful connect clears that one
failure, so :ref:`consecutive_local_origin_failure
<envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>` does not
reach a threshold above 1 from lost connections alone. A configured success rate or failure
percentage detector may still find a host that keeps dropping multiplexed connections, and so may
``consecutive_5xx`` outside split mode. This behavior can be temporarily reverted by setting the
runtime guard ``envoy.reloadable_features.outlier_detection_count_connection_termination_once`` to
``false``.
