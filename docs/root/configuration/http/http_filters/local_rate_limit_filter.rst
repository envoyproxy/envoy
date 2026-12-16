.. _config_http_filters_local_rate_limit:

Local rate limit
================

* Local rate limiting :ref:`architecture overview <arch_overview_local_rate_limit>`
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.local_ratelimit.v3.LocalRateLimit``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.local_ratelimit.v3.LocalRateLimit>`

The HTTP local rate limit filter applies a :ref:`token bucket
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.token_bucket>` rate
limit when the request's route or virtual host has a per filter
:ref:`local rate limit configuration <envoy_v3_api_msg_extensions.filters.http.local_ratelimit.v3.LocalRateLimit>`.

If the local rate limit token bucket is checked, and there are no tokens available, a 429 response is returned
(the response is configurable). The local rate limit filter then sets the
:ref:`x-envoy-ratelimited<config_http_filters_router_x-envoy-ratelimited>` response header. :ref:`Additional response headers
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.response_headers_to_add>` can be
configured to be returned.

:ref:`Request headers
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.request_headers_to_add_when_not_enforced>` can be
configured to be added to forwarded requests to the upstream when the local rate limit filter is enabled but not enforced.

Depending on the value of the config :ref:`local_rate_limit_per_downstream_connection <envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.local_rate_limit_per_downstream_connection>`,
the token bucket is either shared across all workers or on a per connection basis. This results in the local rate limits being applied either per Envoy process or per downstream connection.
By default the rate limits are applied per Envoy process.

Retry-After header
------------------

When :ref:`enable_retry_after_header
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.enable_retry_after_header>`
is enabled and the filter enforces a 429 response, the response includes ``Retry-After`` using the
``delay-seconds`` form. The delay is the number of seconds until the next token is available in the
bucket that rejected the request, clamped to at least one second.
If ``response_headers_to_add`` sets a ``Retry-After`` header, the filter does not overwrite it.

The header is not emitted for an upstream-generated 429 response, when rate limiting is not
enforced, or when a custom status other than 429 is configured. The option is disabled by default.

.. yamlinclude:: _include/local-rate-limit-retry-after.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.local_ratelimit]
       typed_config
    :emphasize: enable_retry_after_header

Sharing across a local cluster
------------------------------

When
:ref:`local_cluster_rate_limit <envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.local_cluster_rate_limit>`
is configured, Envoy divides each token bucket evenly across the current local cluster membership
by scaling each request's token cost by the membership. For example, with 8 members, a request that
costs 1 token without sharing costs 8 tokens.

If the scaled cost is larger than ``max_tokens``, the bucket can never hold enough tokens for the
request. In this case, Envoy admits the request when the bucket holds ``max_tokens`` tokens and
still consumes the full scaled cost. The bucket goes below zero, and the next request waits until
the bucket refills to ``max_tokens``. The aggregate rate across the local cluster stays at the
configured rate, but the aggregate burst can be one request for each member, which can be larger
than ``max_tokens``.

This behavior applies only to a request that costs ``max_tokens`` or fewer tokens without sharing.
A request that costs more than ``max_tokens`` without sharing remains rejected, and a bucket with
``max_tokens: 0`` rejects every request. This behavior can be temporarily reverted by setting
runtime guard ``envoy.reloadable_features.local_ratelimit_local_cluster_preserve_one_request`` to
``false``.

Example configuration
---------------------

Example filter configuration for a globally set rate limiter (e.g.: all vhosts/routes share the same token bucket):

.. yamlinclude:: _include/local-rate-limit-global-configuration.yaml
   :path:
      static_resources.listeners[0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.http_filters[name=envoy.filters.http.local_ratelimit]


Example filter configuration for a globally disabled rate limiter but enabled for a specific route:

.. yamlinclude:: _include/local-rate-limit-route-specific-configuration.yaml
   :path:
      static_resources.listeners[0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.http_filters[name=envoy.filters.http.local_ratelimit]


The route specific configuration:

.. yamlinclude:: _include/local-rate-limit-route-specific-configuration.yaml
   :path:
      static_resources.listeners[0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.route_config


Note that if this filter is configured as globally disabled and there are no virtual host or route level
token buckets, no rate limiting will be applied.

.. _config_http_filters_local_rate_limit_descriptors:

Using rate limit descriptors for local rate limiting
----------------------------------------------------

Rate limit descriptors can be used to override local per-route rate limiting.
The :ref:`rate limit actions <envoy_v3_api_msg_config.route.v3.RateLimit>` in
:ref:`rate_limits <envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.rate_limits>`
are used to match up a :ref:`local descriptor
<envoy_v3_api_msg_extensions.common.ratelimit.v3.LocalRateLimitDescriptor>` in
the filter config descriptor list. The local descriptor's token bucket
settings are then used to decide if the request should be rate limited or not
depending on whether the local descriptor's entries match the rate limit
actions descriptor entries. If there is no matching descriptor entries,
the default token bucket is used. All the matched local descriptors will be
sorted by tokens per second and try to consume tokens in order, in most cases
if one of them is limited, the remaining descriptors will not consume their tokens.
However, in some cases, it may not work, for example, we have two descriptors
A and B, A is limited 3 requests per second, and B is limited 20 requests per 10 seconds.
Obviously B is stricter than A (token per second), as a result, if we send requests
above 3 in a second, the limited requests from A will also consume tokens of B.
Note that global tokens are not sorted, so we suggest they should be larger than other descriptors.

Example filter configuration using descriptors:

.. yamlinclude:: _include/local-rate-limit-with-descriptors.yaml
   :path:
      static_resources.listeners[0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.route_config

In this example, requests are rate-limited for routes prefixed with "/foo" as follows.
If requests come from a downstream service cluster "foo" for "/foo/bar"
path, then 10 req/min are allowed. But if they come from a downstream service
cluster "foo" for "/foo/bar2" path, then 100 req/min are allowed. Otherwise,
1000 req/min are allowed.

.. _config_http_filters_local_rate_limit_stop_on_match:

Stopping at the first match
^^^^^^^^^^^^^^^^^^^^^^^^^^^

By default, the token bucket of every matched descriptor is consumed. Setting
:ref:`stop_on_match <envoy_v3_api_field_config.route.v3.RateLimit.stop_on_match>` on a
:ref:`rate limit configuration <envoy_v3_api_msg_config.route.v3.RateLimit>` makes the filter skip
all later configurations once that configuration has matched, so later buckets are not consumed.
Earlier configurations still apply, so configurations that should always count must be placed
before the first one with the flag. For the deprecated route and virtual host ``rate_limits``,
only later configurations of the same
:ref:`stage <envoy_v3_api_field_config.route.v3.RateLimit.stage>` are skipped. The filter also
ignores :ref:`apply_on_stream_done <envoy_v3_api_field_config.route.v3.RateLimit.apply_on_stream_done>`
for them and evaluates them all at request time, so a stream-done configuration with the flag can
stop the search there.

The search stops only within one ``rate_limits`` list. When
:ref:`rate_limits_override_option <envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.rate_limits_override_option>`
is ``ALL_LEVELS``, each level is checked against its own token buckets, and a stop in one level's
list does not skip the other levels. Put tiers that should exclude each other in the same list.
The deprecated route and virtual host ``rate_limits`` are the exception: a match on a route
configuration with the flag also skips the virtual host configurations.

A configuration matches when every one of its ``actions`` populates and the resulting descriptor
has at least one entry, so a configuration whose actions are all skipped through
``skip_if_absent`` does not stop the search. In the embedded ``rate_limits``, a configuration
whose
:ref:`hits_addend <envoy_v3_api_field_config.route.v3.RateLimit.hits_addend>` fails to evaluate
does not stop the search either, so the request falls through to later configurations. A match does
not require a configured descriptor with a token bucket for it, so a configuration that always
populates, such as one using ``request_headers`` on a header that is always present, stops the
search even when its descriptor matches no bucket. What a configuration counts does not matter
either: one whose ``hits_addend`` is zero or sets ``is_negative_hits`` still matches and stops the
search. The default token bucket is still consumed according to
:ref:`always_consume_default_token_bucket <envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.always_consume_default_token_bucket>`.

This makes tiered limits easy to express. In the following configuration, ``client-a`` consumes
the 100 req/min bucket and not the shared 10 req/min bucket that every other client consumes. All
requests also consume the 1000 req/min default token bucket, since
``always_consume_default_token_bucket`` defaults to true:

.. code-block:: yaml

  stat_prefix: http_local_rate_limiter
  token_bucket:
    max_tokens: 1000
    tokens_per_fill: 1000
    fill_interval: 60s
  filter_enabled:
    default_value:
      numerator: 100
      denominator: HUNDRED
  filter_enforced:
    default_value:
      numerator: 100
      denominator: HUNDRED
  descriptors:
  - entries:
    - key: tier
      value: client-a
    token_bucket:
      max_tokens: 100
      tokens_per_fill: 100
      fill_interval: 60s
  - entries:
    - key: tier
      value: default
    token_bucket:
      max_tokens: 10
      tokens_per_fill: 10
      fill_interval: 60s
  rate_limits:
  - actions:
    - header_value_match:
        descriptor_key: tier
        descriptor_value: client-a
        headers:
        - name: x-user-id
          string_match:
            exact: client-a
    stop_on_match: true
  - actions:
    - generic_key:
        descriptor_key: tier
        descriptor_value: default

Accounting for usage when a stream completes
--------------------------------------------

Set :ref:`apply_on_stream_done <envoy_v3_api_field_config.route.v3.RateLimit.apply_on_stream_done>`
on an embedded ``rate_limits`` action to update local descriptor token buckets when the stream completes.
This allows :ref:`hits_addend <envoy_v3_api_field_config.route.v3.RateLimit.hits_addend>` in the
filter's ``rate_limits`` to use response headers or final stream information, such as
``%RESP(x-usage)%`` or ``%BYTES_SENT%``.

This works in both the filter-level configuration and the per-route configuration in
:ref:`typed_per_filter_config <envoy_v3_api_field_config.route.v3.Route.typed_per_filter_config>`.
The local rate limit filter ignores ``apply_on_stream_done`` on route and virtual-host
``rate_limits``; those entries continue to apply on the request path.

Example using embedded ``rate_limits``:

.. yamlinclude:: _include/local-rate-limit-stream-done.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.local_ratelimit]
       typed_config.rate_limits

The first action enforces the budget and consumes one token on the request path. The second
charges additional usage reported in the ``x-usage`` response header when the stream completes.
Both actions must match a configured local descriptor. Completion actions update every matching
descriptor bucket without blocking the completed request. Usage exceeding the remaining budget
overdraws the bucket: it borrows future tokens, and later requests are rejected until the refill
repays the debt. The debt is capped at the bucket's ``max_tokens``, and usage beyond the cap is
dropped. The default token bucket is consumed only on the request path.
Missing, empty or invalid formatted usage does not generate a descriptor and logs a warning.
Negative hits addends refund tokens using the existing local descriptor behavior.

To check the budget on the request path without consuming from it, set the first action's
``hits_addend`` to ``number: 0``. A cost of zero from the configuration consumes nothing from the
descriptor bucket and passes while the bucket holds what a cost of one needs. It reserves nothing, so
streams that start before earlier ones complete all pass, and a configuration that must bound
concurrent streams keeps a request-path cost of at least one. With
:ref:`always_consume_default_token_bucket
<envoy_v3_api_field_extensions.filters.http.local_ratelimit.v3.LocalRateLimit.always_consume_default_token_bucket>`
set to false, such a check charges no bucket at all. A formatted request-path cost below one, such as
a request header of ``0``, charges one token, as a cost of one does. Setting the runtime guard ``envoy.reloadable_features.local_ratelimit_zero_cost_probe`` to
false restores the older behavior, which rejects every request whose cost is zero.

With ``local_cluster_rate_limit``, positive charges are divided by the local cluster's token share
factor, while refunds add the specified token count without scaling. This matches request-path
refund behavior. A charge and refund with the same addend do not cancel when the share factor is
less than one.

Request and completion actions share the same bounded cache for wildcard descriptors. A value
first seen at completion creates a bucket and can evict another bucket, including one used for
request enforcement. Revisiting an evicted value creates a fresh bucket with its initial budget.
Size ``max_dynamic_descriptors`` for the combined cardinality of request and completion values.

Completion accounting works with process-wide and per-connection buckets. Request counters and
rate limit response headers reflect the request-path decision; completion accounting does not
change the response or increment request counters again.

As with the global rate limit filter, completion actions also run when the request was rejected
by the rate limit filter. Stream information such as ``%BYTES_SENT%`` includes usage from a local
rate limit response. To account for upstream-reported usage, use a response header such as
``%RESP(x-usage)%`` that is present only when the upstream reports a cost. A missing header
drops the descriptor and logs a warning.

Statistics
----------

The local rate limit filter outputs statistics in the ``<stat_prefix>.http_local_rate_limit.`` namespace.
429 responses -- or the configured status code -- are emitted to the normal cluster :ref:`dynamic HTTP statistics
<config_cluster_manager_cluster_stats_dynamic_http>`.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  enabled, Counter, Total number of requests for which the rate limiter was consulted
  ok, Counter, Total under limit responses from the token bucket
  rate_limited, Counter, Total responses without an available token (but not necessarily enforced)
  enforced, Counter, Total number of requests for which rate limiting was applied (e.g.: 429 returned)

.. _config_http_filters_local_rate_limit_runtime:

Runtime
-------

The HTTP rate limit filter supports the following runtime fractional settings:

http_filter_enabled
  % of requests that will check the local rate limit decision, but not enforce, for a given *route_key* specified
  in the :ref:`local rate limit configuration <envoy_v3_api_msg_extensions.filters.http.local_ratelimit.v3.LocalRateLimit>`.
  Defaults to 0.

http_filter_enforcing
  % of requests that will enforce the local rate limit decision for a given *route_key* specified in the
  :ref:`local rate limit configuration <envoy_v3_api_msg_extensions.filters.http.local_ratelimit.v3.LocalRateLimit>`.
  Defaults to 0. This can be used to test what would happen before fully enforcing the outcome.
