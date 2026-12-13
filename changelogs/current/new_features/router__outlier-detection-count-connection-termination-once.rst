Added the runtime guard ``envoy.reloadable_features.outlier_detection_count_connection_termination_once``,
default ``false``. When set to ``true``, outlier detection counts one locally originated failure
when an upstream connection closes with several requests in flight. The first request the close
resets reports the failure and the rest report none. Other reset reasons still count per request.
In split mode each of the other requests already counted a connect success when it got its upstream
stream, and the connect success of any later request to the host resets the consecutive count.
:ref:`consecutive_local_origin_failure
<envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>` therefore
reaches a threshold above 1 from lost connections only when several connections to the host close
before another request gets an upstream stream.
