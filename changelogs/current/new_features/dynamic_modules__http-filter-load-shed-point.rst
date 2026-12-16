Added :ref:`load_shed_point
<envoy_v3_api_field_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter.load_shed_point>`
to the dynamic module HTTP filter. When the named overload manager load shed point sheds a stream,
Envoy answers it with a ``503`` and the ``OM`` (overload manager) response flag before it calls into
the module, so the module creates no filter for the stream. The filter answers from the first of
its request headers, body or trailers hooks that runs, or from its response headers, body or
trailers hooks for a response from the upstream, and resets the stream when the response already
started.
A local reply of another filter or of the connection manager passes through unchanged. With a load
shed point of its own on the module's memory resource monitor, this sheds only the module's traffic
at a soft threshold below its hard memory limit. The configuration is rejected when the overload
manager has no point with that name, on an upstream filter and on a listener that bypasses the
overload manager. A filter that the route configuration or FCDS creates on such a listener, or that
the per-route actions of an upstream composite filter create, still gets the point and sheds.
