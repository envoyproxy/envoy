The default :ref:`token_bucket
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.token_bucket>` of the HTTP local rate
limit filter is now optional in the per-route configuration, unless ``local_rate_limit_per_downstream_connection`` is
set to true. If it is unset, requests that match no descriptor are allowed. Previously, such a configuration was
rejected. Note that a per-route configuration with neither ``token_bucket`` nor ``descriptors`` is now accepted and
applies no rate limit. With ``ALL_LEVELS``, the ``X-RateLimit-*`` headers of an allowed request now reflect the most
specific level that used a token bucket.
