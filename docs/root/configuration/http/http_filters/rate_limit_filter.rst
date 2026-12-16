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
being sent to the rate limit service, unless an earlier configuration
:ref:`stopped the search <config_http_filters_rate_limit_stop_on_match>`.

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

.. _config_http_filters_rate_limit_stop_on_match:

Stopping at the first match
---------------------------

By default, every rate limit configuration that produces a descriptor is sent to the rate limit
service. A request that matches several configurations is counted against all of them, so the
strictest limit effectively wins. That makes tiered limits, such as a higher limit for one client
and a per-client default for everyone else, awkward to express: each later configuration has to
negate all of the earlier ones.

Setting :ref:`stop_on_match <envoy_v3_api_field_config.route.v3.RateLimit.stop_on_match>` on a
configuration makes the filter skip all later configurations once that configuration has produced a
descriptor. Earlier configurations still apply, so configurations that should always count must be
placed before the first one with the flag. Configurations that
:ref:`apply on stream done <envoy_v3_api_field_config.route.v3.RateLimit.apply_on_stream_done>` are
evaluated separately, so a stop at request time does not affect them. For the deprecated route and
virtual host ``rate_limits``, only later configurations of the same
:ref:`stage <envoy_v3_api_field_config.route.v3.RateLimit.stage>` are skipped.

The search stops only within one ``rate_limits`` list. When
:ref:`rate_limits_override_option <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.rate_limits_override_option>`
is ``ALL_LEVELS``, the lists at every level are evaluated, and a stop in one list does not skip
the others. Put tiers that should exclude each other in the same list. A list at another level,
such as a filter level cap, then always applies. The deprecated route and virtual host
``rate_limits`` are the exception: a match on a route configuration with the flag also skips the
virtual host configurations.

A configuration matches when all of its actions populate and the resulting descriptor has at least
one entry. If an action cannot populate, for example because a required header is missing, the
configuration does not stop the search. The same holds when every action is skipped through
``skip_if_absent``, because the resulting descriptor is empty. In the embedded ``rate_limits``, a
configuration whose
:ref:`hits_addend <envoy_v3_api_field_config.route.v3.RateLimit.hits_addend>` fails to evaluate,
for example because the header it reads is missing or not a number, does not match either, so the
request falls through to later configurations. What a configuration counts does not matter: one
whose ``hits_addend`` is zero or sets ``is_negative_hits`` still matches and stops the search, so
the flag is usually left unset on such configurations.

With the following configuration, a request with ``x-user-id: client-a`` only produces the
``("tier", "client-a")`` descriptor, and a request with any other ``x-user-id`` value produces
``("user", "<x-user-id>")``. A request without the ``x-user-id`` header produces no descriptor:

.. code-block:: yaml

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
    - request_headers:
        header_name: x-user-id
        descriptor_key: user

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
  shadow_over_limit, Counter, Total responses from the rate limit service with a descriptor over limit in shadow mode
  failure_mode_allowed, Counter, "Total requests that were error(s) but were allowed through because
  of :ref:`failure_mode_deny <envoy_v3_api_field_extensions.filters.http.ratelimit.v3.RateLimit.failure_mode_deny>` set to false."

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
