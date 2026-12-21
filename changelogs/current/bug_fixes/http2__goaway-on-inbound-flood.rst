Fixed HTTP/2 connections closed by inbound frame flood protection (``http2.inbound_empty_frames_flood``,
``http2.inbound_priority_frames_flood`` and ``http2.inbound_window_update_frames_flood``) being closed without a
GOAWAY frame. Envoy now sends GOAWAY with ``ENHANCE_YOUR_CALM`` before closing the connection, as RFC 9113 sections
5.4.1 and 10.5 recommend. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.http2_goaway_on_inbound_flood`` to false.
