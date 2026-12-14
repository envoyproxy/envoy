.. _arch_overview_overload_manager:

Overload manager
================

The overload manager protects Envoy itself when it is short of a resource, such as memory, CPU or
connections, because of too many connections or requests. It sheds load, or scales it back, before
Envoy runs out. :ref:`Circuit breaking <arch_overview_circuit_break>`, by contrast, protects
upstream services.

It has:

Resources
    What it measures. A *resource monitor* gives the *pressure* on each resource, from 0 to 1, such
    as the heap that Envoy uses as a fraction of a maximum. The overload manager reads them at an
    interval.
Triggers
    When to act. A trigger turns the pressure on a resource into a *state*, from 0 to 1, when the
    pressure crosses a threshold, or as it rises between two thresholds.
Actions
    What to do. An *overload action*, such as refusing new requests or shortening timeouts, takes
    the highest state of its triggers. Some actions act in proportion to it, others only when it is
    1.
Load shed points
    Where to shed load. A *load shed point*, such as accepting a connection or decoding a request's
    headers, also has triggers, and sheds load there, with a probability of their state.

.. image:: /_static/overload_manager.svg
   :width: 80%
   :align: center
   :alt: On the main thread, resource monitors give triggers the pressure, and triggers give actions
         and load shed points a state. Worker threads act on it.

The main thread reads the resource monitors and works out the states. When the state of an action
changes, it sends it to each worker thread, which acts on its own copy. The state of a load shed
point is shared: a worker reads it each time it decides whether to shed load.

There are exceptions. Some actions, such as shrinking the heap, run on the main thread. Workers
check the limit on :ref:`downstream connections <config_overload_manager_limiting_connections>`
themselves, for each new connection. Load shed points can also ask a :ref:`dynamic module
<config_overload_manager_dynamic_modules>` for the pressure each time, rather than at an interval.

See the :ref:`configuration <config_overload_manager>` for the resource monitors, triggers,
actions and load shed points.

.. _arch_overview_overload_manager-triggers-state:

States
------

.. csv-table::
  :header: State, Value, Meaning
  :widths: 1, 1, 2

  scaling, "From 0, up to 1", "The pressure is below the saturation threshold: actions may act in proportion"
  saturated, 1, "The pressure is at or above the saturation threshold: actions act in full"

If :ref:`append_local_overload
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.append_local_overload>`
is set, the ``503`` responses to requests that the HTTP connection manager refuses because of
overload (``envoy.overload_actions.stop_accepting_requests`` or the
``envoy.load_shed_points.http_connection_manager_decode_headers`` load shed point) have the
:ref:`x-envoy-local-overloaded <config_http_conn_man_headers_x-envoy-local-overloaded>` header.
Requests shed later, by the router, do not.
