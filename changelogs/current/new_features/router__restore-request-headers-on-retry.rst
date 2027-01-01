Added :ref:`restore_request_headers_on_retry <envoy_v3_api_field_config.route.v3.RetryPolicy.restore_request_headers_on_retry>`
to :ref:`RetryPolicy <envoy_v3_api_msg_config.route.v3.RetryPolicy>` to snapshot request headers
before route header finalization and upstream filter execution on the initial attempt and restore
them before each non-hedged retry attempt so per-attempt header mutations do not leak across
retries.
