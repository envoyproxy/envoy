Added the ``envoy_dynamic_module_callback_transport_socket_get_server_name_override``,
``envoy_dynamic_module_callback_transport_socket_get_verify_subject_alt_names_override``,
``envoy_dynamic_module_callback_transport_socket_get_alpn_override`` and
``envoy_dynamic_module_callback_transport_socket_get_alpn_fallback`` transport socket ABI callbacks,
each list getter with a ``_size`` companion, so a dynamic-module upstream transport socket can read
the SNI, SAN verification list and ALPN its connection was created with, such as those tcp_proxy
takes from the ``envoy.network.upstream_server_name``, ``envoy.network.upstream_subject_alt_names``
and ``envoy.network.application_protocols`` filter state. The upstream socket now keeps these options
for its whole life. Envoy keys the connection pool on these fields, as it does for the TLS transport
socket, and the module owns applying and enforcing them in its handshake. The Rust SDK exposes them
as ``get_server_name_override``, ``get_verify_subject_alt_names_override``, ``get_alpn_override``
and ``get_alpn_fallback`` on ``EnvoyTransportSocket``.
