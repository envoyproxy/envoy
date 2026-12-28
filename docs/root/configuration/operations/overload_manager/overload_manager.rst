.. _config_overload_manager:

Overload manager
================

The :ref:`overload manager <arch_overview_overload_manager>` protects Envoy when it is short of a
resource, such as memory, CPU or connections, by shedding or scaling back load. It is configured in
the bootstrap :ref:`overload_manager <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.overload_manager>`
field, with:

:ref:`resource_monitors <envoy_v3_api_field_config.overload.v3.OverloadManager.resource_monitors>`
    What to measure: :ref:`resource monitors <config_overload_manager_resource_monitors>`, each of
    which gives the pressure on a resource, from 0 to 1.
:ref:`actions <envoy_v3_api_field_config.overload.v3.OverloadManager.actions>`
    What to do, and at what pressure: :ref:`overload actions
    <config_overload_manager_overload_actions>`, each with :ref:`triggers
    <config_overload_manager_triggers>` on resources.
:ref:`loadshed_points <envoy_v3_api_field_config.overload.v3.OverloadManager.loadshed_points>`
    Where to shed load, and at what pressure: :ref:`load shed points
    <config_overload_manager_load_shed_points>`, each with triggers on resources.
:ref:`refresh_interval <envoy_v3_api_field_config.overload.v3.OverloadManager.refresh_interval>`
    How often the resource monitors are read. 1 second by default.

For example, to measure the heap against a 2 GiB limit, and at 92% drain HTTP connections, at 95%
refuse new requests, and at 95% close new TCP connections:

.. yamlinclude:: _include/overload-manager-fixed-heap.yaml
    :path: overload_manager

Listeners with :ref:`bypass_overload_manager
<envoy_v3_api_field_config.listener.v3.Listener.bypass_overload_manager>` set bypass the overload
actions.

.. _config_overload_manager_resource_monitors:

Resource monitors
-----------------

Resource monitors are :ref:`extensions <extending>`. Envoy has (see :ref:`all of them
<v3_config_resource_monitors>`):

:ref:`Fixed heap <envoy_v3_api_msg_extensions.resource_monitors.fixed_heap.v3.FixedHeapConfig>`
    The heap that Envoy uses, as a fraction of a maximum that you set.
:ref:`Cgroup memory <config_overload_manager_cgroup_memory>`
    The memory of Envoy's cgroup, as a fraction of its limit.
:ref:`CPU utilization <config_overload_manager_cpu_utilization>`
    The CPU use of the host, or of Envoy's container.
:ref:`Downstream connections <config_overload_manager_limiting_connections>`
    The active downstream connections, as a fraction of a maximum that you set.
:ref:`Dynamic modules <config_overload_manager_dynamic_modules>`
    A resource that your own module measures.

.. _config_overload_manager_cgroup_memory:

Cgroup memory
^^^^^^^^^^^^^

The :ref:`cgroup memory monitor
<envoy_v3_api_msg_extensions.resource_monitors.cgroup_memory.v3.CgroupMemoryConfig>` gives the
memory use of Envoy's cgroup (v1 or v2), as a fraction of its limit. If ``max_memory_bytes`` is
set, the limit is the lower of it and the cgroup's. If the cgroup has no limit (``-1`` in v1, or
``max`` in v2), and ``max_memory_bytes`` is not set, the pressure is 0.

.. yamlinclude:: _include/overload-manager-cgroup-memory.yaml
    :path: overload_manager

.. _config_overload_manager_cpu_utilization:

CPU utilization
^^^^^^^^^^^^^^^

The :ref:`CPU utilization monitor
<envoy_v3_api_msg_extensions.resource_monitors.cpu_utilization.v3.CpuUtilizationConfig>` gives the
CPU use of the host (``mode: HOST``, the default), or of Envoy's container (``mode: CONTAINER``),
such as in Kubernetes, where Envoy shares the node with other workloads.

With ``stop_accepting_requests``, it protects Envoy from a spike of requests that saturates the
CPU, by cheaply refusing some of them. Scaling out is the real fix, but this keeps a fleet out of
cascading failure, and a target CPU use is easier to set than a request rate for each workload:

.. yamlinclude:: _include/cpu_utilization_monitor_overload.yaml
    :path: overload_manager
    :emphasize: resource_monitors

For a container:

.. yamlinclude:: _include/container_cpu_utilization_monitor_overload.yaml
    :path: overload_manager
    :emphasize: resource_monitors

.. _config_overload_manager_dynamic_modules:

Dynamic modules
^^^^^^^^^^^^^^^

A :ref:`dynamic module <arch_overview_dynamic_modules>` can give the pressure on a resource, with a
:ref:`dynamic module resource monitor
<envoy_v3_api_msg_extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor>`.
At each refresh, the module reports the pressure, right away, or later from any thread through a
scheduler. Envoy treats a pressure above 1 as 1, and a negative or non-finite pressure as a failed
update.

A module can also give synchronous feedback. Load shed points with a trigger on the resource then
ask the module for the pressure each time they decide whether to shed load, and tell it about the
load they accept, so that the module can limit new load without waiting for the next refresh. Then
Envoy treats a negative or NaN pressure as 0, and a pressure above 1 as 1.

For example, to shed new requests once the module's ``latency`` resource reaches 0.9:

.. code-block:: yaml

  resource_monitors:
  - name: "queue_latency"
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor
      dynamic_module_config:
        name: "my_module"
      resource_monitor_name: "latency"
  loadshed_points:
  - name: "envoy.load_shed_points.http_connection_manager_decode_headers"
    triggers:
    - name: "queue_latency"
      threshold:
        value: 0.9

A module built with the Rust SDK can report the memory that its Rust code allocates, with the
``TrackingAllocator`` and ``MemoryResourceMonitor`` of the SDK's ``memory`` module:

* The resource monitor must load the same shared object as the module's filters, by the same name
  or local file name: a module loaded from another file is another instance, with its own
  allocator.
* A module whose global allocator is another one reports failed updates (the ``failed_updates``
  statistic).
* On Linux, a module that uses the allocator stays loaded, so a new build of it needs a new path.
* The module can give its allocator a hard limit, such as from its resource monitor's
  configuration. A refused allocation aborts Envoy, unless the module uses a fallible API such as
  ``Vec::try_reserve``, so leave room above the resource monitor's budget for the overload manager
  to act first.

For example, for a module whose ``memory`` resource monitor takes its budget in bytes, here 1 GiB,
with its pressure in the ``overload.my_module_memory.pressure`` gauge:

.. code-block:: yaml

  resource_monitors:
  - name: "my_module_memory"
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor
      dynamic_module_config:
        name: "my_module"
      resource_monitor_name: "memory"
      resource_monitor_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
        value: "1073741824"

To shed only the traffic of the module's HTTP filter as its memory fills, add a load shed point of
its own, with a
trigger on this resource monitor at a soft threshold below the hard limit, and name the point in the
:ref:`load_shed_point
<envoy_v3_api_field_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter.load_shed_point>`
of the module's HTTP filter. Past the threshold, the filter answers new requests with a ``503``
before the module allocates anything for them, and the hard limit stays the backstop. Requests
already in flight keep allocating, and a resource monitor that is not synchronous only updates the
pressure once per ``refresh_interval``, so leave room between the two for both. A threshold
trigger sheds every new request at once, while a ``scaled`` trigger sheds a growing share of them
as the memory fills, which is smoother:

.. yamlinclude:: _include/overload-manager-dynamic-module-load-shed-point.yaml
    :path: overload_manager.loadshed_points

.. yamlinclude:: _include/overload-manager-dynamic-module-load-shed-point.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters

.. _config_overload_manager_adaptive_worker_capacity:

Adaptive Worker Capacity
^^^^^^^^^^^^^^^^^^^^^^^^

The :ref:`adaptive worker capacity resource monitor
<envoy_v3_api_msg_extensions.resource_monitors.adaptive_worker_capacity.v3.AdaptiveWorkerCapacityConfig>`
tracks per-worker real-time burst capacity via a dynamic token bucket and adapts each bucket's
refill rate automatically to keep each worker thread's event-loop utilization near
``target_worker_utilization``. Pressure is reported as ``0.0`` when full burst headroom is
available and ``1.0`` when burst capacity is exhausted. It implements Envoy's synchronous feedback
resource monitor interface so that load shed points can consult worker capacity pressure and report
accepted load directly on the worker thread without waiting for periodic refresh callbacks.

On initial startup the token bucket stays uninitialized (reporting zero pressure) until worker
utilization first exceeds ``target_worker_utilization``, at which point the refill rate snaps to
the worker's observed token consumption rate. Subsequent overload manager refresh cycles adjust the
refill rate log-linearly based on the error relative to ``target_worker_utilization``, scaling down
under overload and scaling up when utilization drops below target and bucket utilization exceeds
``min_bucket_utilization_for_rate_increase``.

Because capacity is tracked per worker via synchronous feedback and periodic main-thread refreshes
always report ``0.0`` pressure, pair this monitor with ``loadshed_points`` rather than periodic
overload ``actions`` (which will not trigger, and the server-wide ``overload.<name>.pressure``
gauge stays ``0``).

All fields on ``AdaptiveWorkerCapacityConfig`` are optional and have defaults (documented in the
proto reference), so an empty configuration works out of the box. A responsive ``OverloadManager``
``refresh_interval`` such as ``0.25s`` pairs well with the default adaptation time.

Example configuration:

.. literalinclude:: _include/adaptive_worker_capacity_monitor_overload.yaml
    :language: yaml
    :lines: 1-12
    :emphasize-lines: 3-6
    :linenos:
    :caption: :download:`adaptive_worker_capacity_monitor_overload.yaml <_include/adaptive_worker_capacity_monitor_overload.yaml>`

.. _config_overload_manager_triggers:

Triggers
--------

A trigger turns the pressure on a resource into the state of an action or load shed point, from 0
to 1. With several triggers, the state is the highest of them.

:ref:`threshold <envoy_v3_api_msg_config.overload.v3.ThresholdTrigger>`
    1 (*saturated*) when the pressure is at or above ``value``, otherwise 0.
:ref:`scaled <envoy_v3_api_msg_config.overload.v3.ScaledTrigger>`
    0 when the pressure is at or below :ref:`scaling_threshold
    <envoy_v3_api_field_config.overload.v3.ScaledTrigger.scaling_threshold>`, 1 (*saturated*) when
    it is at or above :ref:`saturation_threshold
    <envoy_v3_api_field_config.overload.v3.ScaledTrigger.saturation_threshold>`, and in between,
    ``(pressure - scaling_threshold) / (saturation_threshold - scaling_threshold)``.

How an action uses its state depends on the action: some act in proportion to it, others only
when it is saturated.

.. _config_overload_manager_overload_actions:

Overload actions
----------------

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Name
    - What it does
  * - ``envoy.overload_actions.stop_accepting_requests``
    - Refuses new HTTP requests, in proportion to its state, with a ``503`` and the body
      ``envoy overloaded``. Envoy does this once it has the request headers, before it creates the
      request's filter chain.
  * - ``envoy.overload_actions.disable_http_keepalive``
    - Drains downstream HTTP connections, in proportion to its state: on each response, Envoy
      starts to drain the connection, with that probability. HTTP/2 and HTTP/3 connections get a
      ``GOAWAY``. HTTP/1 connections are closed.
  * - ``envoy.overload_actions.stop_accepting_connections``
    - Stops accepting connections on the listeners, when saturated.
  * - ``envoy.overload_actions.reject_incoming_connections``
    - Closes new connections on the listeners, in proportion to its state, as soon as they are
      accepted.
  * - ``envoy.overload_actions.shrink_heap``
    - Releases free memory to the system, when saturated. See :ref:`below
      <config_overload_manager_shrink_heap>`.
  * - ``envoy.overload_actions.reduce_timeouts``
    - Shortens some timeouts, in proportion to its state. See :ref:`below
      <config_overload_manager_reducing_timeouts>`.
  * - ``envoy.overload_actions.reset_high_memory_stream``
    - Resets the downstream HTTP/2 streams that use the most memory. See :ref:`below
      <config_overload_manager_reset_streams>`.
  * - ``envoy.overload_actions.close_idle_http_connections``
    - Closes idle downstream HTTP/3 connections: those idle for at least a minute, or when
      saturated, at least 10 seconds. HTTP/3 only.

If :ref:`append_local_overload
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.append_local_overload>`
is set, responses to requests refused by ``envoy.overload_actions.stop_accepting_requests``, or
by the ``envoy.load_shed_points.http_connection_manager_decode_headers`` load shed point, have the
:ref:`x-envoy-local-overloaded <config_http_conn_man_headers_x-envoy-local-overloaded>` header.
Responses to requests shed by the router (``envoy.load_shed_points.http_downstream_filter_check``)
do not.

.. _config_overload_manager_shrink_heap:

Shrinking the heap
^^^^^^^^^^^^^^^^^^

When saturated, ``envoy.overload_actions.shrink_heap`` releases free memory from the heap to the
system, at an interval, which reduces fragmentation. It can be configured with a
:ref:`ShrinkHeapConfig <envoy_v3_api_msg_config.overload.v3.ShrinkHeapConfig>`:

``timer_interval``
    How often to release memory. 10 seconds by default.
``max_unfreed_memory_bytes``
    The threshold passed to tcmalloc's ``ReleaseMemoryToSystem()``. 100 MiB by default. Other
    allocators ignore it.

.. yamlinclude:: _include/shrink_heap_overload.yaml
    :path:
       overload_manager.actions[name=envoy.overload_actions.shrink_heap]
    :emphasize: typed_config

.. _config_overload_manager_reducing_timeouts:

Reducing timeouts
^^^^^^^^^^^^^^^^^

``envoy.overload_actions.reduce_timeouts`` shortens timeouts, so that Envoy spends less time waiting
for clients. Its :ref:`ScaleTimersOverloadActionConfig
<envoy_v3_api_msg_config.overload.v3.ScaleTimersOverloadActionConfig>` sets, for each kind of
timer, the shortest it can be, when the action is saturated: either a duration (``min_timeout``),
or a percentage of the configured timeout (``min_scale``). In between, the timeout is scaled
between the two, by the action's state.

The kinds of timer are:

``HTTP_DOWNSTREAM_CONNECTION_IDLE``
    The HTTP connection manager's :ref:`idle_timeout
    <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>`.
``HTTP_DOWNSTREAM_CONNECTION_MAX``
    The HTTP connection manager's :ref:`max_connection_duration
    <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration>`.
``HTTP_DOWNSTREAM_STREAM_IDLE``
    The route's :ref:`idle_timeout <envoy_v3_api_field_config.route.v3.RouteAction.idle_timeout>`,
    and the HTTP connection manager's :ref:`stream_idle_timeout
    <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stream_idle_timeout>`.
``HTTP_DOWNSTREAM_STREAM_FLUSH``
    The route's :ref:`flush_timeout <envoy_v3_api_field_config.route.v3.RouteAction.flush_timeout>`,
    and the HTTP connection manager's :ref:`stream_flush_timeout
    <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stream_flush_timeout>`.
``TRANSPORT_SOCKET_CONNECT``
    The filter chain's :ref:`transport_socket_connect_timeout
    <envoy_v3_api_field_config.listener.v3.FilterChain.transport_socket_connect_timeout>`.

For example, to shorten the idle timeout of HTTP connections as the heap fills:

.. yamlinclude:: _include/overload-manager-reduce-timeouts.yaml
    :path:
       overload_manager.actions[name=envoy.overload_actions.reduce_timeouts]

Below 85% heap use, idle connections time out at their ``idle_timeout``. At 95% and above, they time
out after 2 seconds. In between, with an ``idle_timeout`` of 600 seconds, at 92% they time out
after :math:`2s + (600s - 2s) \cdot (95\% - 92\%) / (95\% - 85\%) = 181.4s`.

With ``min_scale: { value: 10 }`` instead of ``min_timeout: 2s``, the shortest timeout is 10% of the
``idle_timeout``: 60 seconds.

Named reduce-timeouts actions
"""""""""""""""""""""""""""""

All the timers of one action share its triggers. To trigger kinds of timer independently, configure
several actions, with names of your own, and a ``ScaleTimersOverloadActionConfig`` each:

* Names cannot start with ``envoy.overload_actions.``, or be the name of a load shed point (as both
  have statistics under ``overload.<name>``).
* ``envoy.overload_actions.reduce_timeouts`` can be configured with them.
* Each kind of timer can be in only one action. Envoy rejects a configuration with a kind of timer
  in two actions, or a named action without a ``ScaleTimersOverloadActionConfig``.
* Timers that are created with a minimum, rather than a kind, are only scaled by
  ``envoy.overload_actions.reduce_timeouts``.

For example, with ``HTTP_DOWNSTREAM_STREAM_IDLE`` and ``HTTP_DOWNSTREAM_CONNECTION_MAX`` triggered by
the heap, and ``HTTP_DOWNSTREAM_CONNECTION_IDLE`` by the cgroup's memory:

.. yamlinclude:: _include/overload-manager-named-reduce-timeouts.yaml
    :path: overload_manager.actions

.. _config_overload_manager_reset_streams:

Resetting streams
^^^^^^^^^^^^^^^^^

``envoy.overload_actions.reset_high_memory_stream`` resets the downstream streams whose buffers use
the most memory. Only HTTP/2 streams have their buffers counted.

It needs :ref:`minimum_account_to_track_power_of_two
<envoy_v3_api_field_config.overload.v3.BufferFactoryConfig.minimum_account_to_track_power_of_two>`,
in :ref:`buffer_factory_config
<envoy_v3_api_field_config.overload.v3.OverloadManager.buffer_factory_config>`. Streams that use at
least :math:`2^{minimum\_account\_to\_track\_power\_of\_two}` bytes are tracked, in 8 buckets, each
for twice the memory of the one before. For example, with 20:

.. yamlinclude:: _include/overload-manager-reset-streams.yaml
    :path: overload_manager
    :emphasize:
       buffer_factory_config
       actions[name=envoy.overload_actions.reset_high_memory_stream]

streams that use at least 1 MiB (:math:`2^{20}` bytes) are tracked, in the buckets:

.. list-table::
  :header-rows: 1

  * - Bucket
    - Streams that use
  * - 0
    - 1 MiB to 2 MiB
  * - 1
    - 2 MiB to 4 MiB
  * - 2
    - 4 MiB to 8 MiB
  * - 3
    - 8 MiB to 16 MiB
  * - 4
    - 16 MiB to 32 MiB
  * - 5
    - 32 MiB to 64 MiB
  * - 6
    - 64 MiB to 128 MiB
  * - 7
    - 128 MiB or more

The action resets streams in more buckets as its state rises, starting from the bucket of the
largest streams: at a state below 1/8 (here, up to 86.25% heap use), the streams in
bucket 7; from 1/8 to 2/8, buckets 6 and 7; and so on, to all of them. Each time the state changes,
each worker resets at most 50 streams, the largest first, so as not to reset too many, or block
the worker long enough for the watchdog to fire. The first buckets should only be reached when
something is badly wrong, such as a stream that buffers 128 MiB.

.. _config_overload_manager_load_shed_points:

Load shed points
----------------

A load shed point is a place in the processing of connections and requests where Envoy can shed
load, with a probability of its state. A connection or request that passes one point can still be
shed at a later one.

The main thread works out the state of overload actions, and posts it to the workers. Load shed
points are checked by the workers, when they reach them, so they react faster, such as to a sudden
spike of traffic. Overload actions suit load that the workers are not processing, such as
``reset_high_memory_stream`` resetting streams that are not making progress.

Extensions can have load shed points of their own, by name. For example, the :ref:`dynamic module
<arch_overview_dynamic_modules>` HTTP, network, listener and UDP listener filters can. A filter on a
listener that :ref:`bypasses the overload manager
<envoy_v3_api_field_config.listener.v3.Listener.bypass_overload_manager>` gets none, unless it was
created by the route configuration or the Filter Chain Discovery Service (FCDS), and upstream HTTP
filters get none.

The dynamic module HTTP filter can also shed its streams itself, before it calls into the module,
at the point that its :ref:`load_shed_point
<envoy_v3_api_field_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter.load_shed_point>`
names. Envoy rejects the filter's configuration when the overload manager has no point with that
name, or when the filter would get none as above, rather than let the filter never shed. The points
come from the bootstrap, so add the point there before a filter configuration names it. A filter
that the route configuration creates, such as through the :ref:`filter chain filter
<arch_overview_http_filters_filter_chain_filter>` or the per-route actions of a composite filter,
or that FCDS creates, on a listener that bypasses the overload manager still gets the point, and
sheds. The per-route actions of an upstream composite filter create the filter as a downstream
one, so it gets the point there too, but it finds at its first hook that it runs in an upstream
filter chain and never sheds there, as no upstream filter does.

The filter answers a shed stream from the first of its request headers, body or trailers hooks that
runs, or from its response headers, body or trailers hooks for a response with the
``via_upstream`` response code details, such as a response that the router passes on from the
upstream. A filter that a composite filter creates late, or whose other delegated filter holds the
headers, can see a later hook first. An answer on the response path replaces a response that the
upstream already produced, and an answer after the response started resets the stream instead. Any
other response, such as a local reply of another filter or of the connection manager, or a response
that another filter sends with response code details of its own, passes through unchanged.

The filter's ``503`` carries the ``OM``
:ref:`response flag <config_access_log_format_response_flags>` and the ``overload``
:ref:`response code details <config_http_conn_man_details>`, while the ``503`` of the connection
manager and of the router at their own points carries no ``OM`` flag, so the access log tells them
apart. The filter's ``503`` has no :ref:`x-envoy-local-overloaded
<config_http_conn_man_headers_x-envoy-local-overloaded>` header and does not count in
``downstream_rq_overload_close``. The point's ``shed_load_count`` counts it, and also counts
streams that Envoy answered before they reached the filter, streams for which a matcher skips the
filter and streams of a filter in an upstream filter chain, so it can exceed the filter's ``503``
replies. For the same reason, the accepted load that a synchronous feedback resource monitor sees
includes streams for which the module creates a filter but never sees the request, and leaves out
the streams that the point sheds for a filter in an upstream filter chain, which the module still
serves. A module that also
checks the same point through its own load shed point callbacks counts the load of a stream twice,
and a point that Envoy itself also checks, such as
``envoy.load_shed_points.http_connection_manager_decode_headers``, sheds a stream at either check,
so name a point of the module's own.

Envoy's load shed points are:

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Name
    - Sheds load by
  * - ``envoy.load_shed_points.tcp_listener_accept``
    - Closing a new TCP connection, before its :ref:`listener filters <life_of_a_request>` are
      created.
  * - ``envoy.load_shed_points.hcm_ondata_creating_codec``
    - Closing a new HTTP connection, when it first receives data, before its codec is created.
  * - ``envoy.load_shed_points.http1_server_abort_dispatch``
    - Stopping processing of HTTP/1 in the codec: sending a local reply, if the response has not
      started, and closing the connection.
  * - ``envoy.load_shed_points.http2_server_reset_stream_on_begin_headers``
    - Refusing a new HTTP/2 stream with ``RST_STREAM(REFUSED_STREAM)`` on its first headers frame,
      before the stream is created.
  * - ``envoy.load_shed_points.http2_server_go_away_on_dispatch``
    - Sending a ``GOAWAY`` on an HTTP/2 connection, which drains it.
  * - ``envoy.load_shed_points.http2_server_go_away_and_close_on_dispatch``
    - Sending a ``GOAWAY`` on an HTTP/2 connection, and closing it straight away. This takes
      precedence over ``http2_server_go_away_on_dispatch``. It is disruptive, so use a very high
      threshold, if at all.
  * - ``envoy.load_shed_points.http3_server_go_away_on_dispatch``
    - Sending a ``GOAWAY`` on an HTTP/3 connection when a new stream is created, which drains it.
  * - ``envoy.load_shed_points.http3_server_go_away_and_close_on_dispatch``
    - Closing an HTTP/3 connection straight away, when a new stream is created, with a QUIC
      ``CONNECTION_CLOSE`` (``QUIC_PEER_GOING_AWAY``), without a ``GOAWAY``. As for HTTP/2, this is
      disruptive.
  * - ``envoy.load_shed_points.http_connection_manager_decode_headers``
    - Refusing a new HTTP request with a local reply, once its headers are decoded, before its
      :ref:`filter chain <life_of_a_request>` is created.
  * - ``envoy.load_shed_points.http_downstream_filter_check``
    - Refusing an HTTP request with a ``503`` from the router, before it creates the upstream
      request. HTTP filters can check it too.
  * - ``envoy.load_shed_points.connection_pool_new_connection``
    - Not making a new upstream connection in a connection pool. A request that has no other
      connection to use fails.
  * - ``envoy.load_shed_points.tcp_proxy_on_data``
    - Closing a TCP proxy connection when it receives data.
  * - ``envoy.load_shed_points.tcp_proxy_upstream_connect``
    - Closing a TCP proxy connection, rather than connecting upstream.

.. _config_overload_manager_limiting_connections:

Limiting active connections
---------------------------

The :ref:`downstream connections monitor
<envoy_v3_api_msg_extensions.resource_monitors.downstream_connections.v3.DownstreamConnectionsConfig>`
limits the active downstream connections across all listeners. Listeners close new connections
over the limit:

.. yamlinclude:: _include/overload-manager-downstream-connections.yaml
    :path: overload_manager

* Set the limit to less than half of the file descriptor limit, to leave room for upstream
  connections, files and so on.
* The limit cannot be changed at runtime.
* Without it, there is no global limit, and Envoy warns at startup.
* Listeners can opt out with :ref:`Listener.ignore_global_conn_limit
  <envoy_v3_api_field_config.listener.v3.Listener.ignore_global_conn_limit>`, and the admin
  listener with :ref:`Admin.ignore_global_conn_limit
  <envoy_v3_api_field_config.bootstrap.v3.Admin.ignore_global_conn_limit>`, such as to probe Envoy
  or collect stats when it is at its limit.

The runtime key ``overload.global_downstream_max_connections`` also sets a global limit, but is
deprecated. If both are set, the resource monitor is used. With the runtime key, connections to
listeners that opt out still count towards the limit.

Listeners can also have limits of their own, which are enforced as well as the global one: see
:ref:`listener configuration <config_listeners>`. An example is in the :ref:`edge best practices
<best_practices_edge>`.

Statistics
----------

Each resource monitor has statistics under ``overload.<name>.``:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  pressure, Gauge, "The pressure, as a percentage"
  failed_updates, Counter, "Failed updates of the pressure"
  skipped_updates, Counter, "Updates skipped, as an update was pending"

Each overload action has statistics under ``overload.<name>.``:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  active, Gauge, "1 if saturated, otherwise 0"
  scale_percent, Gauge, "The state, as a percentage (100 when saturated)"

Each load shed point has statistics under ``overload.<name>.``:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  scale_percent, Gauge, "The state, as a percentage (100 when saturated)"
  shed_load_count, Counter, "How many times load was shed"

And:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  overload.refresh_interval_delay, Histogram, "The delay between refreshes of the resource monitors"
  overload.envoy.overload_actions.shrink_heap.shrink_count, Counter, "How many times the heap was shrunk"
  envoy.overload_actions.reset_high_memory_stream.count, Counter, "How many streams were reset"
