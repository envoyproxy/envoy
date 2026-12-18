Fixed HTTP/2 connections closed because of a malformed request or response (when
:ref:`override_stream_error_on_invalid_http_message
<envoy_v3_api_field_config.core.v3.Http2ProtocolOptions.override_stream_error_on_invalid_http_message>` is false,
the default) being closed without a GOAWAY frame. Envoy now sends GOAWAY with ``PROTOCOL_ERROR`` before closing the
connection, as RFC 9113 section 5.4.1 recommends, so the peer knows why the connection was closed. As a result, a
request rejected this way by an Envoy upstream may be reported as a protocol error (502) rather than a connection
termination (503). This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.http2_goaway_on_invalid_http_message`` to false.
