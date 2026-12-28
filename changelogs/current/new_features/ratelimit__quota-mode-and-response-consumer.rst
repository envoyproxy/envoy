Added :ref:`request_quota_mode
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.request_quota_mode>`,
:ref:`stream_done_quota_mode
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.stream_done_quota_mode>`, and
:ref:`response_consumer
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.response_consumer>` to the
:ref:`rate limit filter <config_http_filters_rate_limit>`. Operators can send ``CHECK`` and
``CONSUME`` quota modes to the rate limit service with response echo validation, and attach a
response consumer to inspect per-descriptor statuses before enforcement. Echo validation for
``DEFAULT`` quota mode requests is implemented in the shared ``GrpcClientImpl``
(affecting ``envoy.filters.http.ratelimit``, ``envoy.filters.network.ratelimit``, and
``envoy.filters.thrift.rate_limit``), is enabled by default, and can be reverted via runtime flag
``envoy.reloadable_features.ratelimit_validate_default_quota_mode_echo``.
