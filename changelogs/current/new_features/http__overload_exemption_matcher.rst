Added :ref:`overload_exemption_matcher <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.overload_exemption_matcher>`
to the HTTP connection manager
to exempt requests matching direct source IP or request header predicates from
``envoy.overload_actions.stop_accepting_requests`` and
``envoy.load_shed_points.http_connection_manager_decode_headers``. No requests are exempt by
default, and other overload mechanisms still apply.
