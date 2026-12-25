.. _config_http_filters_on_demand:

On-demand VHDS, S/RDS and CDS Updates
=====================================

The on demand filter can be used to support either on demand VHDS or S/RDS update together with on demand CDS update
if configured in the filter chain.

The on-demand update filter can be used to request a :ref:`virtual host <envoy_v3_api_msg_config.route.v3.VirtualHost>`
data if it's not already present in the :ref:`Route Configuration <envoy_v3_api_msg_config.route.v3.RouteConfiguration>`. The
contents of the *Host* or *:authority* header is used to create the on-demand request. For an on-demand
request to be created, :ref:`VHDS <envoy_v3_api_field_config.route.v3.RouteConfiguration.vhds>` must be enabled and either *Host*
or *:authority* header be present.

The on-demand update filter can also be used to request a *Route Configuration* data if RouteConfiguration is specified to be
loaded on demand in the :ref:`Scoped RouteConfiguration <envoy_v3_api_msg_config.route.v3.ScopedRouteConfiguration>`.
The contents of the HTTP header is used to find the scope and create the on-demand request.

The on-demand update filter can also be used to request a cluster when the target cluster name is only known after receiving
a request and the cluster is missing - this is a scenario that could happen with
the :ref:`cluster_header <envoy_v3_api_field_config.route.v3.RouteAction.cluster_header>` route action. For an on demand
request to be created, :ref:`odcds <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.odcds>`
(or its :ref:`per route counterpart <envoy_v3_api_field_extensions.filters.http.on_demand.v3.PerRouteConfig.odcds>`)
must be specified and a header specified in :ref:`cluster_header <envoy_v3_api_field_config.route.v3.RouteAction.cluster_header>`
action must be present in the HTTP request.

On-demand VHDS and on-demand S/RDS can not be used at the same time at this point.

On-demand CDS can also be enabled or disabled per virtual host or route. Specifying an extension config
in :ref:`virtual host's typed_per_filter_config <envoy_v3_api_field_config.route.v3.VirtualHost.typed_per_filter_config>` or
the :ref:`route's typed_per_filter_config <envoy_v3_api_field_config.route.v3.Route.typed_per_filter_config>` without
the :ref:`odcds <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.odcds>` field disables
the on demand CDS for requests using this virtual host or route. Conversely,
if :ref:`odcds <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.odcds>` is specified,
on demand CDS is enabled for requests using this virtual host or route.

Statistics
----------

The on-demand CDS config sources emit statistics rooted at *cluster_manager.odcds.*, documented in
the :ref:`cluster manager statistics <config_cluster_manager_odcds_stats>`.

The filter also emits statistics under the HTTP connection manager's stat prefix, as
``http.<stat_prefix>.on_demand.``. They only account for requests that actually had to wait for a
discovery; a request whose route and cluster are already known does not touch them. Route discovery
covers on-demand VHDS and on-demand S/RDS, which the filter cannot tell apart. A route discovery
counts as found when the virtual host (or scoped route configuration) was delivered.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  route_discovery_requested, Counter, Total on-demand route discoveries started.
  route_discovery_found, Counter, Route discoveries that completed with the route configuration available.
  route_discovery_not_found, Counter, Route discoveries that completed without the route configuration becoming available.
  route_discovery_timeout, Counter, Route discoveries that did not complete within the configured ``route_discovery_timeout``.
  route_discovery_cancelled, Counter, Route discoveries abandoned because the stream was destroyed before they completed.
  route_discovery_pending, Gauge, Route discoveries currently in flight.
  route_discovery_duration, Histogram, Time from request to completion of successful (found) route discoveries in milliseconds.
  cluster_discovery_requested, Counter, Total on-demand cluster discoveries started.
  cluster_discovery_available, Counter, Cluster discoveries that completed with the cluster available.
  cluster_discovery_missing, Counter, Cluster discoveries where on-demand CDS reported that the cluster does not exist.
  cluster_discovery_timeout, Counter, Cluster discoveries that timed out before any reply.
  cluster_discovery_cancelled, Counter, Cluster discoveries abandoned because the stream was destroyed before they completed.
  cluster_discovery_pending, Gauge, Cluster discoveries currently in flight.
  cluster_discovery_duration, Histogram, Time from request to completion of successful (available) cluster discoveries in milliseconds.

The duration histograms only record successful discoveries. A timed out discovery always lasts
about the configured timeout, so including it would make the high percentiles meaningless; use the
``timeout`` and ``missing`` counters, for example ``cluster_discovery_timeout`` over
``cluster_discovery_requested``, to track failures. Route discovery only has a timeout if
:ref:`route_discovery_timeout <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.route_discovery_timeout>`
is set. Without it, while the control plane is not answering, requests keep waiting and are not
recorded in the histogram until the route is found; ``route_discovery_pending`` and
``route_discovery_cancelled`` are the signals to watch then.

.. _config_http_filters_on_demand_route_discovery_timeout:

Route discovery timeout
-----------------------

By default a request waits for on-demand VHDS or S/RDS discovery until the management server answers or the
downstream gives up. Setting
:ref:`route_discovery_timeout <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemand.route_discovery_timeout>`
bounds the wait, the same way :ref:`timeout <envoy_v3_api_field_extensions.filters.http.on_demand.v3.OnDemandCds.timeout>`
does for on-demand CDS. When it expires the request is resumed as if the route was not found, so the router
replies with a ``404`` and the ``NR`` response flag, exactly as for a virtual host that does not exist. If the listener has
a catch-all virtual host, the request is routed there instead, again as it would for a route that was not found.

Requests for the same virtual host (or scope) that wait at the same time share the timeout, as they do for
on-demand CDS: it starts with the first of them and the others wait for what remains of it, so they all resume
together. A request that comes after it expired waits for a whole new timeout. For that reason a request that
joins a discovery may wait less than the configured timeout, which the ``route_discovery_duration_us`` field
reports.

The discovery itself is not cancelled and the subscription to the virtual host is kept, so a late answer from the
management server is still applied and serves the requests that come after it. A retry of a timed out request
does not send a new request to the management server, it waits for the answer to the original one.

Because the response code and flags are the ones of a missing route, the timeout is only visible in the
``route_discovery_timeout`` counter and in the ``route_status`` field (``timeout``) and
``route_discovery_duration_us`` field of the filter state below, which an access log can use to tell
timed out requests from genuinely unknown hosts:

.. code-block:: none

  %RESPONSE_CODE% %FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:route_status)%

The timeout is configured on the filter and can not be overridden per route, because the route is not known
while it is being discovered.

.. _config_http_filters_on_demand_filter_state:

Filter state
------------

When a request has to wait for a discovery, the filter stores what happened in the request's filter state
under ``envoy.filters.http.on_demand.discovery``, so that an access log can show which host, virtual host
and cluster were involved and how long each discovery took. The object has
``Request`` life span, so it is carried over to a stream that is recreated after the discovery. It does not
exist for requests that did not wait, and the access log prints ``-`` for them.

.. csv-table::
  :header: Field, Description
  :widths: 1, 3

  host, "The ``:authority`` of the request that waited for route discovery."
  vhost, "The name of the virtual host that was discovered. Only set once a route of the request resolved. For VHDS it has the form ``<route configuration name>/<domain>``, so it also identifies the route configuration."
  cluster, "The cluster that on-demand CDS was asked for."
  route_status, "``pending``, ``found``, ``not_found``, ``timeout`` or ``cancelled``."
  cluster_status, "``pending``, ``available``, ``missing``, ``timeout`` or ``cancelled``."
  route_discovery_duration_us, "Microseconds the route discovery took. Set once it finished, whatever the outcome."
  cluster_discovery_duration_us, "Microseconds the cluster discovery took. Set once it finished, whatever the outcome."

Unlike the duration histograms, the durations are set for every outcome, so a timed out discovery shows how
long the request waited. For example, to log which cluster the request waited for and for how long:

.. code-block:: none

  %FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:cluster)% %FILTER_STATE(envoy.filters.http.on_demand.discovery:FIELD:cluster_discovery_duration_us)%

The cluster name and the host are only available in the filter state and in access logs, not in stat names,
which keeps the number of stats independent of the number of clusters and hosts.

Configuration
-------------
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.on_demand.v3.OnDemand``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.on_demand.v3.OnDemand>`
* :ref:`v3 API reference for per route/virtual host config <envoy_v3_api_msg_extensions.filters.http.on_demand.v3.PerRouteConfig>`
* The filter should be placed before *envoy.filters.http.router* filter in the HttpConnectionManager's filter chain.
