:ref:`consecutive_local_origin_failure <envoy_v3_api_field_config.cluster.v3.OutlierDetection.consecutive_local_origin_failure>`
outlier detection in split mode now counts connect failures and request timeouts separately. Before, a successful
connection reset the counter between request timeouts, so a host that accepted connections but never answered was never
ejected. Now a successful connection resets only the connect failures, and a completed response the router forwards
downstream (``end_stream``, any status) resets both, as do the response headers of an HTTP upstream
that has started answering. The response has to come through the upstream codec, so headers an upstream HTTP filter
sends itself reset nothing. A timeout under ``x-envoy-upstream-rq-timeout-alt-response`` stays a connection level failure.
Only the router reports request level failures, so Redis op
timeouts and Dubbo server timeouts still count as connection level failures. This behavior can be reverted by setting
the runtime guard ``envoy.reloadable_features.outlier_split_local_origin_request_failures`` to ``false``.
