Added the runtime guard ``envoy.reloadable_features.outlier_detection_count_connection_termination_once``,
disabled by default. When enabled, outlier detection counts one locally originated failure when an
upstream connection closes with several requests in flight, instead of one per request the close
resets, and the other requests that close resets report no failure. Other reset reasons still count
per request. In split mode each of those requests already counted a connect success when it got its
upstream stream, and the connect success of any later request to the host resets the consecutive
count, so
:ref:`consecutive_local_origin_failure
<envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>` reaches a
threshold above 1 from lost connections only when several connections to the host close before
another request gets an upstream stream.
