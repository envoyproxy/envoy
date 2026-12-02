Added :ref:`propagate_response_headers_to_internal_connection
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.TunnelingConfig.propagate_response_headers_to_internal_connection>`
to save the headers of an established tunnel for requests on the internal connection. They are
readable as ``UPSTREAM_FILTER_STATE(envoy.internal_listener.tunnel_state:FIELD:<header-name>)``.
