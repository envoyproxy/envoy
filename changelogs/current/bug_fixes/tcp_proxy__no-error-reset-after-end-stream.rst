Fixed tcp_proxy HTTP CONNECT origination sending ``RST_STREAM(INTERNAL_ERROR)`` when the downstream
connection closes cleanly after the request side already encoded ``end_stream`` but the tunneled
response is still open. The stream reset now carries ``NO_ERROR`` so the peer does not report a
transport error for a clean tunnel teardown. This behavioral change can be temporarily reverted by
setting runtime guard
``envoy.reloadable_features.tcp_tunnel_client_no_error_reset_after_end_stream`` to ``false``.
