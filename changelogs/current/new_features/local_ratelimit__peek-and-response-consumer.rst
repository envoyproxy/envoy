Added :ref:`request_mode
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.request_mode>` and
:ref:`response_consumer
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.response_consumer>`
to the :ref:`local rate limit HTTP filter <config_http_filters_local_rate_limit>`. ``PEEK`` mode
checks matched buckets on the request path without consuming tokens. A configured consumer can
inspect descriptor statuses and override the enforcement decision.
