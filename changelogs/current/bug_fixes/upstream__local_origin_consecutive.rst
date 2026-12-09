Fixed :ref:`consecutive_local_origin_failure <envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>`
outlier detection never ejecting a host in split mode when upstream requests time out. A successful connection reset
the counter between timeouts. Connect failures and request timeouts are now counted separately: a successful connection
resets only the connect failures, and a completed response the router forwards downstream (``end_stream``, any status) resets
both. Only the router reports request level failures, so Redis op timeouts and Dubbo server timeouts still count as
connection level failures. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.outlier_split_local_origin_request_failures`` to ``false``.
