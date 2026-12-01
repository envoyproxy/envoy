.. _config_overload_manager:

Overload manager
================

The :ref:`overload manager <arch_overview_overload_manager>` is configured in the Bootstrap
:ref:`overload_manager <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.overload_manager>`
field.

An example configuration of the overload manager is shown below. It shows a
configuration to drain HTTP/X connections when heap memory usage reaches 92%
(configured via ``envoy.overload_actions.disable_http_keepalive``), to stop
accepting requests when heap memory usage reaches 95% (configured via
``envoy.overload_actions.stop_accepting_requests``) and to stop accepting new
TCP connections when memory usage reaches 95% (configured via
``envoy.load_shed_points.tcp_listener_accept``).

.. code-block:: yaml

   refresh_interval:
     seconds: 0
     nanos: 250000000
   resource_monitors:
     - name: "envoy.resource_monitors.fixed_heap"
       typed_config:
         "@type": type.googleapis.com/envoy.extensions.resource_monitors.fixed_heap.v3.FixedHeapConfig
         max_heap_size_bytes: 2147483648
   actions:
     - name: "envoy.overload_actions.disable_http_keepalive"
       triggers:
         - name: "envoy.resource_monitors.fixed_heap"
           threshold:
             value: 0.92
     - name: "envoy.overload_actions.stop_accepting_requests"
       triggers:
         - name: "envoy.resource_monitors.fixed_heap"
           threshold:
             value: 0.95
    loadshed_points:
      - name: "envoy.load_shed_points.tcp_listener_accept"
        triggers:
          - name: "envoy.resource_monitors.fixed_heap"
            threshold:
              value: 0.95

Resource monitors
-----------------

The overload manager uses Envoy's :ref:`extension <extending>` framework for defining
resource monitors. Envoy's builtin resource monitors are listed
:ref:`here <v3_config_resource_monitors>`.

.. _config_overload_manager_cgroup_memory:

Cgroup Memory
^^^^^^^^^^^^^

The cgroup memory resource monitor tracks memory pressure by reading memory usage and limits from the cgroup memory subsystem.
This monitor supports both cgroup v1 and cgroup v2.

The monitor reports memory pressure as a ratio of current memory usage to the memory limit. The limit is determined by:

1. The cgroup memory limit as reported by the monitor. This is the typical case.
2. If max_memory_bytes is configured, the minimum between the configured max_memory_bytes value and the cgroup memory limit.
   In this case, max_memory_bytes serves as an upper bound on the memory limit used for pressure calculations.

When no memory limit is set in cgroup (indicated by -1 in v1 or "max" in v2), the pressure is reported as 0.

Example configuration:

.. code-block:: yaml

   resource_monitors:
     - name: "envoy.resource_monitors.cgroup_memory"
       typed_config:
         "@type": type.googleapis.com/envoy.extensions.resource_monitors.cgroup_memory.v3.CgroupMemoryConfig
         max_memory_bytes: 1073741824  # 1GB

This can be combined with actions to shed load when memory pressure increases:

.. code-block:: yaml

   actions:
     - name: "envoy.overload_actions.stop_accepting_requests"
       triggers:
         - name: "envoy.resource_monitors.cgroup_memory"
           threshold:
             value: 0.95  # Trigger at 95% memory utilization

.. _config_overload_manager_dynamic_modules:

Dynamic Modules
^^^^^^^^^^^^^^^

A :ref:`dynamic module <arch_overview_dynamic_modules>` can implement a resource monitor through the
:ref:`dynamic module resource monitor
<envoy_v3_api_msg_extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor>`.
At each refresh interval the module reports the pressure of the resource, right away or later from
any thread through a scheduler. Envoy treats a pressure above 1 as 1, and a negative or non-finite
pressure as a failed update.

A module can also enable synchronous feedback. Load shed points with a trigger on the resource then
ask the module for the pressure each time they decide whether to shed load, and tell it about the
load they accept, so that the module can limit new load without waiting for the next refresh. In
this mode Envoy treats a negative or NaN pressure as 0, and a pressure above 1 as 1.

The following configuration sheds new requests once the pressure that the module reports for the
``queue_latency`` resource reaches 0.9.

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

A module built with the Rust SDK can report the memory that its Rust code allocates this way, with
the ``TrackingAllocator`` and ``MemoryResourceMonitor`` of the ``memory`` module of the SDK. The
resource monitor must load the same shared object as the filters of the module, by the same name or
local file name, since a module loaded from another file is a separate instance with an allocator of
its own. A module whose global allocator is another one reports failed updates, which the
``failed_updates`` statistic of the resource counts. On Linux, a module that uses the allocator
stays loaded, so a new build of the module needs a new path. The module can also give its allocator
a hard limit, for example from the configuration of its resource monitor. A refused allocation
aborts Envoy unless the module makes it with a fallible API such as ``Vec::try_reserve``, so the
hard limit should leave room above the budget of the resource monitor for the overload manager to
act first.

The following configuration reports the pressure of the module ``my_module`` in the
``overload.my_module_memory.pressure`` gauge, for a module whose ``memory`` resource monitor takes
its budget in bytes as its configuration, here 1 GiB.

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

.. _config_overload_manager_triggers:

Triggers
--------

Triggers connect resource monitors to actions. There are two types of triggers supported:

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Type
    - Description
  * - :ref:`threshold <envoy_v3_api_msg_config.overload.v3.ThresholdTrigger>`
    - Sets the action state to 1 (= *saturated*) when the resource pressure is above a threshold, and to 0 otherwise.
  * - :ref:`scaled <envoy_v3_api_msg_config.overload.v3.ScaledTrigger>`
    - Sets the action state to 0 when the resource pressure is below the
      :ref:`scaling_threshold <envoy_v3_api_field_config.overload.v3.ScaledTrigger.scaling_threshold>`,
      ``(pressure - scaling_threshold)/(saturation_threshold - scaling_threshold)`` when
      ``scaling_threshold < pressure < saturation_threshold``, and to 1 (*saturated*) when the
      pressure is above the
      :ref:`saturation_threshold <envoy_v3_api_field_config.overload.v3.ScaledTrigger.saturation_threshold>`."

.. _config_overload_manager_overload_actions:

Overload actions
----------------

The following overload actions are supported:

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Name
    - Description

  * - envoy.overload_actions.stop_accepting_requests
    - Envoy will immediately respond with a 503 response code to new requests

  * - envoy.overload_actions.disable_http_keepalive
    - Envoy will drain HTTP/2 and HTTP/3 connections using ``GOAWAY`` with a
      drain grace period. For HTTP/1, Envoy will set a drain timer to close the
      more idle recently used connections.

  * - envoy.overload_actions.stop_accepting_connections
    - Envoy will stop accepting new network connections on its configured listeners

  * - envoy.overload_actions.reject_incoming_connections
    - Envoy will reject incoming connections on its configured listeners without processing any data

  * - envoy.overload_actions.shrink_heap
    - Envoy will periodically try to shrink the heap by releasing free memory to the system

  * - envoy.overload_actions.reduce_timeouts
    - Envoy will reduce the waiting period for a configured set of timeouts. See
      :ref:`below <config_overload_manager_reducing_timeouts>` for details on configuration.

  * - envoy.overload_actions.reset_high_memory_stream
    - Envoy will reset expensive streams to terminate them. See
      :ref:`below <config_overload_manager_reset_streams>` for details on configuration.

  * - envoy.overload_actions.close_idle_http_connections
    - Envoy will close idle downstream HTTP/3 QUIC connections when the action is active.
      When the action is *saturated*, connections will be closed more aggressively with a 10-second minimum idle threshold.
      When the action is in a *scaled active* state, the 1-minute idle timer threshold is respected.
      Note that this action is currently only supported for HTTP/3 QUIC connections.

Exempting trusted requests
--------------------------------

To allow selected requests through while shedding ordinary traffic, configure the HTTP connection
manager's :ref:`overload_exemption_matcher
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.overload_exemption_matcher>`.
Matching requests bypass ``envoy.overload_actions.stop_accepting_requests`` and
``envoy.load_shed_points.http_connection_manager_decode_headers``. By default, no requests are exempt.
The exemption applies only to that HTTP connection manager; other connection managers on the same
listener retain their own rejection policy. Other overload actions and load shed points, including
connection rejection, codec creation shedding, keepalive disabling and timeout reduction, still apply.

The predicate uses the existing matching API with direct source IP and request header inputs,
including AND, OR and NOT combinations. It is evaluated after header decoding and before creating
HTTP filters, when the overload action is active or the load shed point is configured. Unsupported
inputs are rejected when configuring the HTTP connection manager; insufficient data never grants
an exemption.

For example, the following HTTP connection manager field requires a direct loopback peer and a
probe marker header:

.. code-block:: yaml

  overload_exemption_matcher:
    and_matcher:
      predicate:
      - single_predicate:
          input:
            name: envoy.matching.inputs.direct_source_ip
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DirectSourceIPInput
          value_match:
            exact: 127.0.0.1
      - single_predicate:
          input:
            name: envoy.matching.inputs.request_headers
            typed_config:
              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: x-health-probe
          value_match:
            exact: "true"

The direct source IP is the connected peer's address, unaffected by PROXY protocol or
``x-forwarded-for``. Request headers have not passed through HTTP filters, so filter-based header
sanitization or authorization cannot establish trust for this check. Do not rely on a probe header
alone if untrusted clients can supply it. A direct-IP-only rule exempts every request from the
matching peer, including any traffic that peer forwards. Use an OR predicate matching ``127.0.0.1``
and ``::1`` to exempt all direct loopback requests.

For a dedicated administrative listener, :ref:`bypass_overload_manager
<envoy_v3_api_field_config.listener.v3.Listener.bypass_overload_manager>` remains available to bypass
overload management for that listener. The listener bypass takes precedence: a non-matching HCM
exemption predicate does not re-enable overload protection on a bypassed listener.

.. _config_overload_manager_shrink_heap:

Shrink Heap
^^^^^^^^^^^

The ``envoy.overload_actions.shrink_heap`` overload action will periodically attempt to
release free memory from the heap back to the operating system when the action is triggered.
This is useful for reducing memory fragmentation and returning unused memory to the system,
particularly when using tcmalloc.

The action can be optionally configured with
:ref:`ShrinkHeapConfig <envoy_v3_api_msg_config.overload.v3.ShrinkHeapConfig>`:

.. list-table::
  :header-rows: 1
  :widths: 1, 1, 2

  * - Parameter
    - Default
    - Description
  * - timer_interval
    - 10s
    - Interval at which the shrink heap action checks if memory should be released
  * - max_unfreed_memory_bytes
    - 104857600 (100MB)
    - Maximum amount of unfreed memory to retain before releasing to the system

Example configuration:

.. literalinclude:: _include/shrink_heap_overload.yaml
    :language: yaml
    :lines: 45-53
    :emphasize-lines: 2-5
    :linenos:
    :caption: :download:`shrink_heap_overload.yaml <_include/shrink_heap_overload.yaml>`

If no ``typed_config`` is provided, the action will use default values.

Load Shed Points
----------------

Load Shed Points are similar to overload actions as they are dependent on a
given trigger to activate which determines whether Envoy ends up shedding load at
the given point in a connection or stream lifecycle.

For a given request on a newly created connection, we can think of the
configured load shed points as a decision tree at key junctions of a connection
/ stream lifecycle. While a connection / stream might pass one junction, it
is possible that later on the conditions might change causing Envoy to shed load
at a later junction.

In comparision to analogous overload actions, Load Shed Points are more
reactive to changing conditions, especially in cases of large traffic spikes.
Overload actions can be better suited in cases where Envoy is deciding to shed load
but the worker threads aren't actively processing the connections or streams that
Envoy wants to shed. For example
``envoy.overload_actions.reset_high_memory_stream`` can reset streams that are
using a lot of memory even if those streams aren't actively making progress.

Compared to overload actions, Load Shed Points are also more flexible to
integrate custom (e.g. company inteneral) Load Shed Points as long as the extension
has access to the Overload Manager to request the custom Load Shed Point.

For example, the :ref:`dynamic module <arch_overview_dynamic_modules>` HTTP, network, listener
and UDP listener filters can get custom Load Shed Points by name and shed load at them. A filter
on a listener that :ref:`bypasses the overload manager
<envoy_v3_api_field_config.listener.v3.Listener.bypass_overload_manager>` gets no Load Shed Point,
unless the route configuration or the Filter Chain Discovery Service (FCDS) created it, and an
upstream HTTP filter gets none.

The following core load shed points are supported:

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Name
    - Description

  * - envoy.load_shed_points.tcp_listener_accept
    - Envoy will reject (close) new TCP connections. This occurs before the
      :ref:`Listener Filter Chain <life_of_a_request>` is created.

  * - envoy.load_shed_points.http_connection_manager_decode_headers
    - Envoy will reject new HTTP streams by sending a local reply. This occurs
      right after the HTTP codec has finished parsing headers but before the
      :ref:`HTTP Filter Chain is instantiated <life_of_a_request>`.

  * - envoy.load_shed_points.http1_server_abort_dispatch
    - Envoy will reject processing HTTP1 at the codec level. If a response has
      not yet started, Envoy will send a local reply. Envoy will then close the
      connection.

  * - envoy.load_shed_points.http2_server_go_away_on_dispatch
    - Envoy will send a ``GOAWAY`` while processing HTTP2 requests at the codec
      level which will eventually drain the HTTP/2 connection.

  * - envoy.load_shed_points.hcm_ondata_creating_codec
    - Envoy will close the connections before creating codec if Envoy is under
      pressure, typically memory. This happens once getting data from the
      connection.

  * - envoy.load_shed_points.http_downstream_filter_check
    - Envoy will send local reply directly before creating an upstream request in
      the router if Envoy is under resource pressure, typically memory. This change
      makes load shed check available in HTTP decoder filters.

  * - envoy.load_shed_points.connection_pool_new_connection
    - Envoy will stop creating new connections in the connection pool when
      it is under pressure (typically memory pressure). If a new connection is
      rejected by this load shed point and there is no available capacity
      to serve the downstream request, the downstream request will fail.

  * - envoy.load_shed_points.http2_server_go_away_and_close_on_dispatch
    - Envoy will send a ``GOAWAY`` while processing HTTP2 requests at the codec
      level AND immediately force close the downstream connection. If both this and
      ``http2_server_go_away_on_dispatch`` are configured and shouldShedLoad()
      returns true for both, this takes precedence. This is a disruptive action
      (causes downstream connections to ungracefully close) that should only be
      used with a very high threshold (if at all).

  * - envoy.load_shed_points.http2_server_reset_stream_on_begin_headers
    - Envoy will reject new HTTP/2 streams at the codec level on the initial header frame
      by sending a ``RST_STREAM(REFUSED_STREAM)`` before allocating stream or header objects.

  * - envoy.load_shed_points.tcp_proxy_on_data
    - Envoy will close the downstream TCP connection in the TCP proxy filter when receiving data
      (e.g., during early data buffering or active proxying) if Envoy is under resource pressure,
      typically memory.

  * - envoy.load_shed_points.tcp_proxy_upstream_connect
    - Envoy will close the downstream TCP connection in the TCP proxy filter when establishing an
      upstream connection if Envoy is under resource pressure, typically memory.

.. _config_overload_manager_reducing_timeouts:

Reducing timeouts
^^^^^^^^^^^^^^^^^

The ``envoy.overload_actions.reduce_timeouts`` overload action will reduce the amount of time Envoy
will spend waiting for some interactions to finish in response to resource pressure. The amount of
reduction can be configured per timeout type by specifying the minimum timer value to use when the
triggering resource monitor detects saturation. The minimum value for each timeout can be specified
either by providing a scale factor to apply to the configured maximum, or as a concrete duration
value.

As an example, here is a single overload action entry that enables timeout reduction:

.. code-block:: yaml

  name: "envoy.overload_actions.reduce_timeouts"
  triggers:
    - name: "envoy.resource_monitors.fixed_heap"
      scaled:
        scaling_threshold: 0.85
        saturation_threshold: 0.95
  typed_config:
    "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
    timer_scale_factors:
      - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
        min_timeout: 2s

It configures the overload manager to change the amount of time that HTTP connections are allowed
to remain idle before being closed in response to heap size. When the heap usage is less than 85%,
idle connections will time out at their usual time, which is configured through
:ref:`HttpConnectionManager.common_http_protocol_options.idle_timeout <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>`.
When the heap usage is at or above 95%, idle connections will be closed after the specified
``min_timeout``, here 2 seconds. If the heap usage is between 85% and 95%, the idle connection timeout
will vary between those two based on the formula for the :ref:`scaled trigger <config_overload_manager_triggers>`
So if ``RouteAction.idle_timeout = 600 seconds`` and heap usage is at 92%, idle connections will time
out after :math:`2s + (600s - 2s) \cdot (95\% - 92\%) / (95\% - 85\%) = 181.4s`.

Note in the example that the minimum idle time is specified as an absolute duration. If, instead,
``min_timeout: 2s`` were to be replaced with ``min_scale: { value: 10 }``, the minimum timer value
would be computed based on the maximum (specified elsewhere). So if ``idle_timeout`` is
again 600 seconds, then the minimum timer value would be :math:`10\% \cdot 600s = 60s`.

Named reduce-timeouts actions
"""""""""""""""""""""""""""""

By default all timers in ``timer_scale_factors`` share the action-level triggers and their scale
factors are driven by the maximum pressure across those triggers. To give groups of timer types
independent triggers, configure multiple actions with unique names and a
:ref:`ScaleTimersOverloadActionConfig
<envoy_v3_api_msg_config.overload.v3.ScaleTimersOverloadActionConfig>` ``typed_config``. The
``typed_config`` identifies these named action instances as ``reduce_timeouts`` actions. The
well-known ``envoy.overload_actions.reduce_timeouts`` name remains supported for existing
configurations. Custom names cannot use the reserved ``envoy.overload_actions.`` prefix.

The legacy ``envoy.overload_actions.reduce_timeouts`` action and named instances can coexist in the
same configuration. Each action may configure one or more timer types that share its triggers, and
each timer type can be claimed by at most one legacy or named action. A timer type that is not
configured by any action is not scaled by the overload manager. If multiple actions claim the same
timer type, the configuration is rejected with an error that identifies both actions. A named
action without a ``ScaleTimersOverloadActionConfig`` or with a name that collides with another
well-known overload action is also rejected at startup. Action names cannot duplicate load shed
point names because both emit stats under the ``overload.<name>`` prefix.

Timers created with an explicit minimum instead of a timer type always use the legacy
``envoy.overload_actions.reduce_timeouts`` action. If only named instances are configured, these
timers remain unscaled.

.. code-block:: yaml

  actions:
    - name: "fixed_heap_timeouts"
      triggers:
        - name: "envoy.resource_monitors.fixed_heap"
          scaled:
            scaling_threshold: 0.85
            saturation_threshold: 0.95
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_STREAM_IDLE
            min_timeout: 2s
          - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
            min_timeout: 1s
    - name: "custom_resource_timeouts"
      triggers:
        - name: "envoy.resource_monitors.custom_resource"
          scaled:
            scaling_threshold: 0.7
            saturation_threshold: 0.9
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 1s

In this configuration ``HTTP_DOWNSTREAM_STREAM_IDLE`` and ``HTTP_DOWNSTREAM_CONNECTION_MAX`` are
driven by ``fixed_heap``, while ``HTTP_DOWNSTREAM_CONNECTION_IDLE`` is independently driven by
``custom_resource``. Each action exposes ``active`` and ``scale_percent`` stats under its configured
name, for example ``overload.custom_resource_timeouts.scale_percent``.

.. _config_overload_manager_limiting_connections:

Limiting Active Connections
---------------------------

To limit the total number of active downstream connections allowed across all
listeners configure :ref:`downstream connections monitor <envoy_v3_api_msg_extensions.resource_monitors.downstream_connections.v3.DownstreamConnectionsConfig>` in Overload Manager:

.. code-block:: yaml

   resource_monitors:
     - name: "envoy.resource_monitors.global_downstream_max_connections"
       typed_config:
         "@type": type.googleapis.com/envoy.extensions.resource_monitors.downstream_connections.v3.DownstreamConnectionsConfig
         max_active_downstream_connections: 1000

:ref:`Downstream connections monitor <envoy_v3_api_msg_extensions.resource_monitors.downstream_connections.v3.DownstreamConnectionsConfig>` does not
support runtime updates for the configured value of :ref:`max_active_downstream_connections
<envoy_v3_api_field_extensions.resource_monitors.downstream_connections.v3.DownstreamConnectionsConfig.max_active_downstream_connections>`
One could also set this limit via specifying an integer through the runtime key
``overload.global_downstream_max_connections``, though this key is deprecated and will be removed in future.
The connection limit is recommended to be less than
half of the system's file descriptor limit, to account for upstream connections, files, and other
usage of file descriptors.

If the value is unspecified, there is no global limit on the number of active downstream connections
and Envoy will emit a warning indicating this at startup. To disable the warning without setting a
limit on the number of active downstream connections, the runtime value may be set to a very large
limit (~2e9).
Listeners can opt out of this global connection limit by setting
:ref:`Listener.ignore_global_conn_limit <envoy_v3_api_field_config.listener.v3.Listener.ignore_global_conn_limit>`
to true. Similarly, you can opt out the admin listener by setting
:ref:`Admin.ignore_global_conn_limit <envoy_v3_api_field_config.bootstrap.v3.Admin.ignore_global_conn_limit>`.
You may want to opt out a listener to be able to probe Envoy or collect stats while it is otherwise at its
connection limit. Note that connections to listeners that opt out are still tracked and count towards the
global limit.

If it is desired to only limit the number of downstream connections for a particular listener,
per-listener limits can be set via the :ref:`listener configuration <config_listeners>`.

One may simultaneously specify both per-listener and global downstream connection limits and the
conditions will be enforced independently. For instance, if it is known that a particular listener
should have a smaller number of open connections than others, one may specify a smaller connection
limit for that specific listener and allow the global limit to enforce resource utilization among
all listeners.

An example configuration can be found in the :ref:`edge best practices document <best_practices_edge>`.

.. _config_overload_manager_reset_streams:

Reset Streams
^^^^^^^^^^^^^

.. warning::
   Resetting streams via an overload action currently only works with HTTP2.

The ``envoy.overload_actions.reset_high_memory_stream`` overload action will reset
expensive streams. This requires :ref:`minimum_account_to_track_power_of_two
<envoy_v3_api_field_config.overload.v3.BufferFactoryConfig.minimum_account_to_track_power_of_two>` to be
configured via :ref:`buffer_factory_config
<envoy_v3_api_field_config.overload.v3.OverloadManager.buffer_factory_config>`.
To understand the memory class scheme in detail see :ref:`minimum_account_to_track_power_of_two
<envoy_v3_api_field_config.overload.v3.BufferFactoryConfig.minimum_account_to_track_power_of_two>`

As an example, here is a partial Overload Manager configuration with minimum
threshold for tracking and a single overload action entry that resets streams:

.. code-block:: yaml

  buffer_factory_config:
    minimum_account_to_track_power_of_two: 20
  actions:
    name: "envoy.overload_actions.reset_high_memory_stream"
    triggers:
      - name: "envoy.resource_monitors.fixed_heap"
        scaled:
          scaling_threshold: 0.85
          saturation_threshold: 0.95
  ...

We will only track streams using >=
:math:`2^{minimum\_account\_to\_track\_power\_of\_two}` worth of allocated memory in
buffers. In this case, by setting the :ref:`minimum_account_to_track_power_of_two
<envoy_v3_api_field_config.overload.v3.BufferFactoryConfig.minimum_account_to_track_power_of_two>`
to 20 we will track streams using >= 1MiB since :math:`2^{20}` is 1MiB. Streams
using >= 1MiB will be classified into 8 power of two sized buckets. Currently,
the number of buckets is hardcoded to 8.  For this example, the buckets are as
follows:

.. list-table::
  :header-rows: 1
  :widths: 1, 2

  * - Bucket index
    - Contains streams using
  * - 0
    - [1MiB,2MiB)
  * - 1
    - [2MiB,4MiB)
  * - 2
    - [4MiB,8MiB)
  * - 3
    - [8MiB,16MiB)
  * - 4
    - [16MiB,32MiB)
  * - 5
    - [32MiB,64MiB)
  * - 6
    - [64MiB,128MiB)
  * - 7
    - >= 128MiB

The above configuration also configures the overload manager to reset our tracked
streams based on heap usage as a trigger. When the heap usage is less than 85%,
no streams will be reset.  When heap usage is at or above 85%, we start to
reset buckets according to the strategy described below. When the heap
usage is at 95% all streams using >= 1MiB memory are eligible for reset.
This overload action will reset up to 50 streams (this is a hardcoded limit)
per worker everytime the action is invoked. This is both to reduce the amount
of streams that end up getting reset and to prevent the worker thread from
locking up and triggering the Watchdog system.

Given that there are only 8 buckets, we partition the space with a gradation of
:math:`gradation = (saturation\_threshold - scaling\_threshold)/8`. Hence at 85%
heap usage we reset streams in the last bucket e.g. those using ``>= 128MiB``. At
:math:`85\% + 1 * gradation` heap usage we reset streams in the last two buckets
e.g. those using ``>= 64MiB``, prioritizing the streams in the last bucket since
there's a hard limit on the number of streams we can reset per invokation.
At :math:`85\% + 2 * gradation` heap usage we reset streams in the last three
buckets e.g. those using ``>= 32MiB``. And so forth as the heap usage is higher.

It's expected that the first few gradations shouldn't trigger anything, unless
there's something seriously wrong e.g. in this example streams using ``>=
128MiB`` in buffers.

CPU Intensive Workload Brownout Protection
------------------------------------------

The ``envoy.overload_actions.stop_accepting_requests`` overload action can be used
to protect workloads from browning-out when an unexpected spike in the number of
requests the workload receives that causes the CPU to become saturated. This overload
action when used in conjunction with the ``envoy.resource_monitors.cpu_utilization``
resource monitor can reduce the pressure on the CPU by cheaply rejecting new requests.
While the real mitigation for such request spikes are horizantally scaling the workload,
this overload action can be used to ensure the fleet does not get into a cascading failure
mode.
Some platform owners may choose to install this overload action by default to protect the fleet,
since it is easier to configure a target CPU utilization percentage than to configure a request rate per
workload. This supports monitoring both HOST CPU Utilization and K8s Container CPU Utilization.
By default it's using ``mode: HOST``, to trigger overload actions on Container CPU usage,
use ``mode: CONTAINER`` to set the calculation strategy to evaluate Container CPU stats.

.. literalinclude:: _include/cpu_utilization_monitor_overload.yaml
    :language: yaml
    :lines: 43-55
    :emphasize-lines: 3-13
    :linenos:
    :caption: :download:`cpu_utilization_monitor_overload.yaml <_include/cpu_utilization_monitor_overload.yaml>`

Loadshedding in K8s environment
-------------------------------

In a Kubernetes environment, where Envoy workloads often share node resources with other applications, configuring this
overload action with a target container CPU utilization percentage offers a more adaptable approach than defining a fixed
request rate. This ensures that Envoy workloads can dynamically manage their CPU usage based on container-level metrics
without impacting other co-located workloads.

The ``envoy.overload_actions.stop_accepting_requests`` overload action can be utilized to safeguard Envoy workloads
in a Kubernetes environment from experiencing degraded performance during unexpected spikes in incoming requests
that saturate the container's allocated CPU resources. When combined with the ``envoy.resource_monitors.cpu_utilization``
resource monitor, this overload action can effectively reduce Container CPU pressure by rejecting new requests at a minimal
computational cost.

.. literalinclude:: _include/container_cpu_utilization_monitor_overload.yaml
    :language: yaml
    :lines: 1-14
    :emphasize-lines: 3-14
    :linenos:
    :caption: :download:`container_cpu_utilization_monitor_overload.yaml <_include/container_cpu_utilization_monitor_overload.yaml>`


Statistics
----------

Each configured resource monitor has a statistics tree rooted at ``overload.<name>.``
with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  pressure, Gauge, Resource pressure as a percent
  failed_updates, Counter, Total failed attempts to update the resource pressure
  skipped_updates, Counter, Total skipped attempts to update the resource pressure due to a pending update
  refresh_interval_delay, Histogram, Latencies for the delay between overload manager resource refresh loops

Each configured overload action has a statistics tree rooted at *overload.<name>.*
with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  active, Gauge, "Active state of the action (0=scaling, 1=saturated)"
  scale_percent, Gauge, "Scaled value of the action as a percent (0-99=scaling, 100=saturated)"

Each configured Load Shed Point has a statistics tree rooted at *overload.<name>.*
with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  scale_percent, Gauge, "Scaled value of the action as a percent (0-99=scaling, 100=saturated)"
  shed_load_count, Counter, "Total count the load is sheded"
