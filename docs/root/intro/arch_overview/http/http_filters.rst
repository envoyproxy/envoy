.. _arch_overview_http_filters:

HTTP filters
============

Much like the :ref:`network level filter <arch_overview_network_filters>` stack, Envoy supports an
HTTP level filter stack within the connection manager.

Filters can be written that operate on HTTP level messages without knowledge of the underlying physical
protocol (HTTP/1.1, HTTP/2, etc.) or multiplexing capabilities.

HTTP filters can be downstream HTTP filters, associated with a given listener and doing stream processing on each
downstream request before routing, or upstream HTTP filters, associated with a given cluster and doing stream processing once per upstream request, after the router filter.

There are three types of HTTP level filters:

**Decoder**
    Decoder filters are invoked when the connection manager is decoding parts of the
    request stream (headers, body, and trailers).
**Encoder**
    Encoder filters are invoked when the connection manager is about to encode parts of
    the response stream (headers, body, and trailers).
**Decoder/Encoder**
    Decoder/Encoder filters are invoked both when the connection manager is
    decoding parts of the request stream and when the connection manager is about to encode parts of
    the response stream.

The API for HTTP level filters allows the filters to operate without knowledge of the underlying
protocol.

Like network level filters, HTTP filters can stop and continue iteration to subsequent
filters. This allows for more complex scenarios such as health check handling, calling a rate
limiting service, buffering, routing, generating statistics for application traffic such as
DynamoDB, etc.

HTTP level filters can also share state (static and dynamic) among themselves within the context
of a single request stream. Refer to :ref:`data sharing between filters <arch_overview_data_sharing_between_filters>`
for more details.

.. tip::
   See the HTTP filters :ref:`configuration <config_http_filters>` and
   :ref:`protobuf <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.http_filters>`
   sections for reference documentation.

   See :ref:`here <extension_category_envoy.filters.http>` for included filters.

.. _arch_overview_http_filters_ordering:

Filter ordering
---------------

Filter ordering in the :ref:`http_filters <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.http_filters>`
field matters. If filters are configured in the following order, where ``A`` and ``B`` are
decoder/encoder filters and ``C`` is the terminal router filter, which is a decoder filter only:

.. yamlinclude:: _include/http-filters-ordering.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters

The connection manager will invoke decoder filters in the order: ``A``, ``B``, ``C``.
On the other hand, the connection manager will invoke encoder filters in the **reverse**
order: ``B``, ``A`` (``C`` would come first if it were also an encoder filter).

Conditional filter configuration
--------------------------------

There is some support for having the filter configuration used change based on the incoming
request. See the :ref:`composite filter <config_http_filters_composite>` for details on how to
configure a match tree that can resolve filter configuration to use for a given request.

.. _arch_overview_http_filters_route_mutation:

Filter route mutation
---------------------

During downstream HTTP filter chain processing, when ``decodeHeaders()`` is invoked by a filter, the
connection manager performs route resolution and sets a *cached route* pointing to an upstream
cluster.

Downstream HTTP filters have the capability to directly mutate this *cached route* after route resolution, via the
``setRoute`` callback and :repo:`DelegatingRoute <source/common/router/delegating_route_impl.h>`
mechanism.

A filter may create a derived/child class of ``DelegatingRoute`` to override specific methods
(for example, the route’s timeout value or the route entry’s cluster name) while preserving
the rest of the properties/behavior of the base route that the ``DelegatingRoute`` wraps around.
Then, ``setRoute`` can be invoked to manually set the cached route to this ``DelegatingRoute``
instance. An example of such a derived class can be found in :repo:`ExampleDerivedDelegatingRouteEntry
<test/test_common/delegating_route_utility.h>`.

If no other filters in the chain modify the cached route selection (for example, a common operation
that filters do is ``clearRouteCache()``, and ``setRoute`` will not survive that), this route
selection makes its way to the router filter which finalizes the upstream cluster that the request
will be forwarded to.

In addition to updating the route ``setRoute()`` and ``clearRouteCache()``, downstream HTTP filters could also refresh the
cluster by invoking ``refreshRouteCluster()`` if the cluster specifier of route supports it. At this point only
the :ref:`matcher based cluster specifier <config_http_cluster_specifier_matcher>` and the
:ref:`dynamic modules cluster specifier <config_http_cluster_specifier_dynamic_modules>` support the
``refreshRouteCluster()`` callback.

This callback will not update the cached route but only refresh the cluster selection. This is
suggested to replace ``clearRouteCache()`` if you only want to determine the target cluster based on
the latest request attributes that have been updated by the filters and do not want to configure
multiple similar routes at the route table.

Security Considerations
~~~~~~~~~~~~~~~~~~~~~~~

.. attention::

   **Route cache clearing and route-dependent authorization**: Clearing the route cache can cause
   Envoy to recompute route matching after earlier HTTP filters have already processed the request.
   This can be security-sensitive when filters that make route-dependent authorization decisions
   run before filters that mutate route-matching inputs.

   Route matching may depend on request headers, dynamic metadata, filter state, the request path,
   or other request attributes. If one of these inputs is modified by a later filter and that filter
   clears the route cache, subsequent filters and the router may observe a different route than the
   one seen by earlier filters.

   Filters that may clear the route cache include:

   * :ref:`Lua filter <config_http_filters_lua>` - via ``clearRouteCache()`` method
   * :ref:`ext_proc filter <config_http_filters_ext_proc>` - when configured with ``CLEAR`` route cache action or when response contains ``clear_route_cache`` directive
   * :ref:`Golang filter <config_http_filters_golang>` - via ``clearRouteCache()`` API
   * :ref:`Language filter <config_http_filters_language>` - when ``clear_route_cache`` is enabled
   * :ref:`JSON to metadata filter <config_http_filters_json_to_metadata>` - when ``clear_route_cache`` is enabled
   * :ref:`IP tagging filter <config_http_filters_ip_tagging>` - when sanitizing headers
   * Custom filters that call ``clearRouteCache()`` on the decoder callbacks

   Operators should carefully review HTTP filter ordering when using route-dependent authorization
   filters such as :ref:`RBAC <config_http_filters_rbac>`, :ref:`ExtAuthZ <config_http_filters_ext_authz>`,
   or :ref:`JWT <config_http_filters_jwt_authn>`. Avoid enabling route cache clearing for untrusted
   mutation sources, and consider placing route-dependent authorization filters after filters that
   mutate route-matching inputs when possible.

.. _arch_overview_http_filters_per_filter_config:

Route specific config
---------------------

The per filter config map can be used to provide
:ref:`route <envoy_v3_api_field_config.route.v3.Route.typed_per_filter_config>` or
:ref:`virtual host <envoy_v3_api_field_config.route.v3.VirtualHost.typed_per_filter_config>` or
:ref:`route configuration <envoy_v3_api_field_config.route.v3.RouteConfiguration.typed_per_filter_config>`
specific config for HTTP filters.


The key of the per filter config map should match the :ref:`filter config name
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpFilter.name>`.


For example, given following HTTP filter config:

.. yamlinclude:: _include/http-filters-names.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters
    :emphasize:
       [name=custom-filter-name-for-lua].name
       [name=envoy.filters.http.buffer].name

The ``custom-filter-name-for-lua`` and ``envoy.filters.http.buffer`` will be used as the key to lookup
related per filter config.


Use of per filter config map is filter specific. See the :ref:`HTTP filter documentation <config_http_filters>`
for if and how it is utilized for every filter.

.. _arch_overview_http_filters_route_based_filter_chain:

Route based filter chain
------------------------

There is support for having different filter chains for different routes. There are currently two
different ways to achieve this:

* Configuring complete route level filter chains by using the
  :ref:`filter chain filter <config_http_filters_filter_chain>`.
* Simulating route level filter chains by disabling filters in the ``http_filters`` chain for
  specific routes, or enabling filters that are disabled by default for specific routes.

.. _arch_overview_http_filters_filter_chain_filter:

Filter chain filter based route filter chain
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The :ref:`filter chain filter <config_http_filters_filter_chain>` is a general solution for route
level filter chains. It inserts a placeholder entry in ``http_filters`` and then lets every route
configure a complete filter chain of its own through the per filter config map.

The filter chain filter:

* does not require the filters used in the route level chain to provide any route level
  configuration support — any HTTP filter can be used as is, and different routes can use
  different configurations of the same filter naturally.
* can compose global filters and route level filter chains easily: the route level chain runs
  exactly where the ``filter_chain`` filter sits in the ``http_filters`` list, so global filters
  before and after it keep their positions.
* supports multiple route level chains by configuring multiple ``filter_chain`` filter entries in
  ``http_filters``, for example one before the global authentication filter and another one after
  it.
* allows adding a new filter to the chain for a specific route by only updating the route
  configuration, without touching ``http_filters`` and draining downstream connections.

See the :ref:`filter chain filter <config_http_filters_filter_chain>` documentation for more
details and example configurations.

.. _arch_overview_http_filters_disabled_flag_based_filter_chain:

Disabled flag based route filter chain
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Before the filter chain filter was introduced, route based filter chains could be simulated by
disabling or enabling filters in the ``http_filters`` chain for specific routes. This still works
and is fine if it meets your requirements. There are two different modes for this:

* Disabling a filter in the filter chain for specific routes.
* Overriding a filter in the filter chain that is disabled by default and enabling it for specific
  routes.

By default, the filter chain is the same for all routes and all filters are enabled. However, a filter
can be disabled for specific routes by using the :ref:`FilterConfig <envoy_v3_api_msg_config.route.v3.FilterConfig>`
and setting the :ref:`disabled field <envoy_v3_api_field_config.route.v3.FilterConfig.disabled>` in the
per filter config map in the route configuration. See the
:ref:`Route specific config <arch_overview_http_filters_per_filter_config>` section for more details.

For example, given following HTTP filter config:

.. yamlinclude:: _include/http-filters-route-disable.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters
    :emphasize:
       [name=buffer]
       [name=lua]

Both the ``buffer`` and ``lua`` filters are enabled by default. If we want to disable the ``buffer`` filter
for a specific route, we can set the per filter config map in the route configuration:

.. yamlinclude:: _include/http-filters-route-disable.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[0].typed_per_filter_config

In addition, we can set a filter to be disabled by default by setting the :ref:`disabled field
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpFilter.disabled>`
in the HttpFilter configuration and then enable it for specific routes if needed.

For example, given following HTTP filter config:

.. yamlinclude:: _include/http-filters-route-enable.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters
    :emphasize:
       [name=buffer].disabled
       [name=lua].disabled

Both the ``buffer`` and ``lua`` filters are disabled by default. If we want to enable one of them
for a specific route, we can set per filter config map in the route configuration:

.. yamlinclude:: _include/http-filters-route-enable.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       routes[0].typed_per_filter_config


Legitimate route-specific configuration for filter (like the above ``lua`` filter) is valid way to
enable the filter for the route.

Note that this approach has the following limitations:

* It requires the filters to support route level filter configuration to override the filter
  configuration in ``http_filters``, or all routes will share the same configuration.
* If we want to add a new filter to the chain for a specific route, we still need to update
  ``http_filters`` and drain downstream connections.

The :ref:`filter chain filter <config_http_filters_filter_chain>` has no such limitations and is
the suggested way to configure route based filter chains.
