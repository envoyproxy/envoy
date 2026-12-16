Added :ref:`load_shed_point
<envoy_v3_api_field_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter.load_shed_point>`
to the dynamic module HTTP filter. When the named overload manager load shed point sheds a stream,
Envoy answers it with a ``503`` and the ``OM`` (overload manager) response flag before it calls into
the module, so the module creates no filter for the stream. With a load shed point of its own on the
module's memory resource monitor, this sheds only the traffic of the module's HTTP filter at a soft
threshold below its hard memory limit. The configuration is rejected when the overload manager has
no point with that name. It is also rejected on an upstream filter and on a listener that bypasses
the overload manager, except for the filters that the route configuration, FCDS or the per-route
actions of an upstream composite filter create, which still get the point.
