Fixed the UDP proxy :ref:`matcher
<envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.matcher>` and the HTTP connection
manager :ref:`forward_client_cert_matcher
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.forward_client_cert_matcher>`
to reject matcher configurations with validation errors, such as ``keep_matching: true``, at config
time. Previously such configurations were accepted, and the UDP proxy could crash on the first matching
packet.
