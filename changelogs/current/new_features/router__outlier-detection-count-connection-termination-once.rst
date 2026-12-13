Added the runtime guard ``envoy.reloadable_features.outlier_detection_count_connection_termination_once``,
disabled by default. When enabled, outlier detection counts one locally originated failure when an
upstream connection closes with several requests in flight, instead of one per request the close
resets, and the other requests that close resets report nothing to outlier detection, so a success
rate or failure percentage detector does not see them either. Other reset reasons still count per
request. In split mode the next connection's first successful connect clears that one failure, so
:ref:`consecutive_local_origin_failure
<envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>` does not
reach a threshold above 1 from lost connections alone.
