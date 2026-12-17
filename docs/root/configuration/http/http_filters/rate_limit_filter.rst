.. _config_http_filters_rate_limit:

Rate limit
==========

* Global rate limiting :ref:`architecture overview <arch_overview_global_rate_limit>`
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.ratelimit.v3.RateLimit``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.ratelimit.v3.RateLimit>`

The HTTP rate limit filter will call the rate limit service when the request has one or more rate
limit configurations. The rate limit configurations can be set on the filter with
:ref:`rate_limits <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.rate_limits>`,
or per virtual host or route with
:ref:`RateLimitPerRoute.rate_limits <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimitPerRoute.rate_limits>`
in the ``typed_per_filter_config``, which takes precedence over the filter level configurations.
More than one configuration can apply to a request. Each configuration results in a descriptor
being sent to the rate limit service.

The deprecated route level :ref:`rate_limits <envoy_v3_api_field_config.route.v3.RouteAction.rate_limits>`
and virtual host level :ref:`rate_limits <envoy_v3_api_field_config.route.v3.VirtualHost.rate_limits>`
are only used when neither of the above is set, and only the ones that match the filter
:ref:`stage <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.stage>` setting apply.
Whether the deprecated virtual host rate limit configurations apply to a route is set by
:ref:`vh_rate_limits <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimitPerRoute.vh_rate_limits>`
in the route's ``typed_per_filter_config``. This replaces the deprecated
:ref:`include_vh_rate_limits <envoy_v3_api_field_config.route.v3.RouteAction.include_vh_rate_limits>`.

* :ref:`OVERRIDE <envoy_v3_api_enum_value_extensions.filters.http.ratelimit.v3.RateLimitPerRoute.VhRateLimitsOptions.OVERRIDE>`
  (the default): the virtual host configurations apply only if the route has no
  :ref:`rate limit configurations <envoy_v3_api_field_config.route.v3.RouteAction.rate_limits>`.
* :ref:`INCLUDE <envoy_v3_api_enum_value_extensions.filters.http.ratelimit.v3.RateLimitPerRoute.VhRateLimitsOptions.INCLUDE>`:
  both the route and the virtual host configurations apply.
* :ref:`IGNORE <envoy_v3_api_enum_value_extensions.filters.http.ratelimit.v3.RateLimitPerRoute.VhRateLimitsOptions.IGNORE>`:
  the virtual host configurations never apply to the route.

An empty ``rate_limits`` list on a route is the same as not setting the field, so it does not stop
the virtual host rate limits. To exempt a route from them, set ``vh_rate_limits`` to ``IGNORE``:

.. yamlinclude:: _include/rate-limit-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[0]

If the rate limit service is called, and the response for any of the descriptors is over limit, a
429 response is returned (the response is configurable via :ref:`rate_limited_status <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.rate_limited_status>`). The rate limit filter also sets the :ref:`x-envoy-ratelimited<config_http_filters_router_x-envoy-ratelimited>` header,
unless :ref:`disable_x_envoy_ratelimited_header <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.disable_x_envoy_ratelimited_header>` is
set to true.

If there is an error in calling rate limit service or rate limit service returns an error and :ref:`failure_mode_deny <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.failure_mode_deny>` is
set to true, a 500 response is returned.

Retry-After header
------------------

When :ref:`enable_retry_after_header
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.enable_retry_after_header>` is
enabled and the filter enforces a 429 response, the response includes ``Retry-After`` using the
``delay-seconds`` form. The delay is the largest ``duration_until_reset`` among the over-limit
descriptor statuses returned by the rate limit service, clamped to at least one second. This makes
the delay long enough for every matched over-limit rule reported by the service to reset.
If the rate limit service returns a ``Retry-After`` header, the filter does not overwrite it.

The header is not emitted for an upstream-generated 429 response, when rate limiting is not
enforced, when a custom status other than 429 is configured, or when the service does not return an
over-limit descriptor status. The option is disabled by default.

.. yamlinclude:: _include/rate-limit-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ratelimit]
       typed_config
    :emphasize: enable_retry_after_header

.. _config_http_filters_rate_limit_composing_actions:

Composing Actions
-----------------

Each :ref:`rate limit action <envoy_v3_api_msg_config.route.v3.RateLimit>` in a rate limit
configuration populates a descriptor entry. A vector of descriptor entries compose a descriptor. To
create more complex rate limit descriptors, actions can be composed in any order. The descriptor
will be populated in the order the actions are specified in the configuration.

Example 1
^^^^^^^^^

For example, to generate the following descriptor:

.. code-block:: cpp

  ("generic_key", "some_value0")
  ("source_cluster", "from_cluster")

The configuration would be:

.. yamlinclude:: _include/rate-limit-routes.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[0]
       typed_per_filter_config

Example 2
^^^^^^^^^

If an action doesn't append a descriptor entry, no descriptor is generated for
the configuration.

For the following configuration:

.. yamlinclude:: _include/rate-limit-routes.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[1]
       typed_per_filter_config

If a request did not set :ref:`x-forwarded-for<config_http_conn_man_headers_x-forwarded-for>`,
no descriptor is generated.

If a request sets :ref:`x-forwarded-for<config_http_conn_man_headers_x-forwarded-for>`, the
the following descriptor is generated:

.. code-block:: cpp

  ("generic_key", "some_value1")
  ("remote_address", "<trusted address from x-forwarded-for>")
  ("source_cluster", "from_cluster")

.. _config_http_filters_rate_limit_rate_limit_override:

Rate Limit Override
-------------------

A :ref:`rate limit action <envoy_v3_api_msg_config.route.v3.RateLimit>` can optionally contain
a :ref:`limit override <envoy_v3_api_msg_config.route.v3.RateLimit.Override>`. The limit value
will be appended to the descriptor produced by the action and sent to the ratelimit service,
overriding the static service configuration.

The override can be configured to be taken from the :ref:`Dynamic Metadata
<envoy_v3_api_msg_config.core.v3.Metadata>` under a specified
:ref:`key <envoy_v3_api_msg_type.metadata.v3.MetadataKey>`.
If the value is misconfigured or key does not exist, the override configuration is ignored.

Example 3
^^^^^^^^^

The following configuration

.. yamlinclude:: _include/rate-limit-routes.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[2]
       typed_per_filter_config

.. _config_http_filters_rate_limit_override_dynamic_metadata:

Will lookup the value of the dynamic metadata. The value must be a structure with integer field
"requests_per_unit" and a string field "unit" which is parseable to :ref:`RateLimitUnit enum
<envoy_v3_api_enum_type.v3.RateLimitUnit>`. For example, with the following dynamic metadata
the rate limit override of 42 requests per hour will be appended to the rate limit descriptor.

.. code-block:: yaml

  test.filter.key:
    test:
      requests_per_unit: 42
      unit: HOUR

Descriptor extensions
---------------------

Rate limit descriptors are extensible with custom descriptors. For example, :ref:`computed descriptors
<envoy_v3_api_msg_extensions.rate_limit_descriptors.expr.v3.Descriptor>` extension allows using any of the
:ref:`request attributes <arch_overview_request_attributes>` as a descriptor value:

.. yamlinclude:: _include/rate-limit-routes.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[3]
       typed_per_filter_config

:ref:`HTTP matching input functions <arch_overview_matching_api>` are supported as descriptor producers:

.. yamlinclude:: _include/rate-limit-routes.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[4]
       typed_per_filter_config

The above example produces an entry with the key ``custom`` and the value of
the request header ``x-header-name``. If the header is absent, then the
descriptor entry is not produced, and no descriptor is generated. If the header
value is present but is an empty string, then the descriptor is generated but
no entry is added.

Statistics
----------

The rate limit filter outputs statistics in the ``cluster.<route target cluster>.ratelimit.<optional stat prefix>.`` namespace.
429 responses or the configured :ref:`rate_limited_status <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.rate_limited_status>` are emitted to the normal cluster :ref:`dynamic HTTP statistics
<config_cluster_manager_cluster_stats_dynamic_http>`.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  ok, Counter, Total under limit responses from the rate limit service
  error, Counter, Total errors contacting the rate limit service
  over_limit, Counter, total over limit responses from the rate limit service
  over_limit_overridden, Counter, Total over limit responses allowed by a response consumer
  shadow_over_limit, Counter, Total responses from the rate limit service with a descriptor over limit in shadow mode
  stream_done_error, Counter, Total errors from ``apply_on_stream_done`` calls to the rate limit service
  failure_mode_allowed, Counter, "Total requests that were error(s) but were allowed through because
  of :ref:`failure_mode_deny <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.failure_mode_deny>` set to false."

Two-step quota modes and response consumers
-------------------------------------------

Set :ref:`request_quota_mode
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.request_quota_mode>` to
``CHECK`` to evaluate limits on the request path without consuming quota. Set
:ref:`stream_done_quota_mode
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.stream_done_quota_mode>` to
``CONSUME`` to deduct actual usage unconditionally on ``apply_on_stream_done`` rules. The client
requires the rate limit service to echo the requested ``quota_mode`` in ``RateLimitResponse`` and
treats any mismatch as a service error. Echo validation for ``DEFAULT`` requests can be temporarily
disabled with ``envoy.reloadable_features.ratelimit_validate_default_quota_mode_echo``. The filter
skips ``CONSUME`` when this filter rejects the request locally, and records stream-done failures in
``stream_done_error``. Because ``CONSUME`` is non-idempotent, Envoy disables retries on ``CONSUME``
calls for ``envoy_grpc`` clients (overriding ``GrpcService.retry_policy``); ``google_grpc`` clients
control retries separately through gRPC ``channel_args`` and ``service_config``.

.. warning::

  ``request_quota_mode`` applies to every route handled by this filter instance. If you set it to
  ``CHECK``, routes without ``apply_on_stream_done`` rules never deduct quota. Use a separate filter
  instance for routes that need single-step consumption.

Configure :ref:`response_consumer
<envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.response_consumer>` to inspect
per-descriptor statuses before enforcement. This option requires a registered
``ResponseConsumerFactory`` extension and requires ``request_quota_mode`` to be ``CHECK``. The
filter invokes the consumer only when ``filter_enforced`` is enabled and the filter generates at
least one descriptor. It applies backend ``dynamic_metadata`` and ``request_headers_to_add`` before
calling the consumer, even if the filter later rejects the request.

On ``OK`` or ``OverLimit``, the consumer can keep the default decision, allow an over-limit
request, or force rejection. Allowing an over-limit request increments ``ok`` and
``over_limit_overridden``, and suppresses ``over_limit``, ``x-envoy-ratelimited``,
``X-RateLimit-*``, and backend ``response_headers_to_add``. Forcing rejection on ``OK`` suppresses
``X-RateLimit-*`` and ``Retry-After`` headers. On ``Error``, the filter always increments ``error`` and follows
``failure_mode_deny`` or ``failure_mode_deny_percent``, ignoring consumer allow or reject
decisions. Requesting a route-cache clear applies only when the request continues, and refreshes
the route context before ``apply_on_stream_done`` runs.

Dynamic Metadata
----------------
.. _config_http_filters_ratelimit_dynamic_metadata:

The ratelimit filter emits dynamic metadata as an opaque ``google.protobuf.Struct``
*only* when the gRPC ratelimit service returns a :ref:`RateLimitResponse
<envoy_v3_api_msg_service.ratelimit.v3.RateLimitResponse>` with a filled :ref:`dynamic_metadata
<envoy_v3_api_field_service.ratelimit.v3.RateLimitResponse.dynamic_metadata>` field.

By default metadata is stored under the ``envoy.filters.http.ratelimit`` namespace. The namespace can be changed by setting the
:ref:`metadata_namespace <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.metadata_namespace>` in the filter
configuration.

Runtime
-------

The HTTP rate limit filter supports the following runtime settings:

ratelimit.<route_key>.http_filter_enabled
  % of requests that will call the rate limit service for a given *route_key* specified in the
  :ref:`rate limit configuration <envoy_v3_api_msg_config.route.v3.RateLimit>`. Defaults to 100.
