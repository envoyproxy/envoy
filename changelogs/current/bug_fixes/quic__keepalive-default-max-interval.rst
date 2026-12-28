Fixed the default QUIC keepalive ``max_interval``, which was 15 milliseconds instead of 15 seconds
when :ref:`connection_keepalive <envoy_v3_api_field_config.core.v3.QuicProtocolOptions.connection_keepalive>`
was configured without
:ref:`max_interval <envoy_v3_api_field_config.core.v3.QuicKeepAliveSettings.max_interval>`. Client
connections used a 15 millisecond keepalive timeout and ignored any ``initial_interval`` of 15
milliseconds or more.
