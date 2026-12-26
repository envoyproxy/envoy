The text output of the ``/clusters`` admin endpoint is now rendered in chunks of whole clusters instead
of all at once. With the runtime guard ``envoy.reloadable_features.admin_filter_yield_between_chunks``
enabled, a response with many clusters no longer blocks the main thread for the whole render, and with
:ref:`per_connection_buffer_limit_bytes
<envoy_v3_api_field_config.bootstrap.v3.Admin.per_connection_buffer_limit_bytes>` also set, it is no
longer buffered whole for slow clients. A cluster that is removed while the response is being sent may
be missing from it. The JSON output is unchanged.
