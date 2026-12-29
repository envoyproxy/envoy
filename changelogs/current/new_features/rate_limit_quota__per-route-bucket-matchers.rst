Added support for overriding the
:ref:`bucket_matchers <envoy_v3_api_field_extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaOverride.bucket_matchers>`
of the rate limit quota filter per virtual host and route. Previously Envoy rejected such a
configuration, or ignored it if it was marked optional. Overriding the ``domain`` is not supported,
and a configuration that does is still rejected, or ignored if it is marked optional.
