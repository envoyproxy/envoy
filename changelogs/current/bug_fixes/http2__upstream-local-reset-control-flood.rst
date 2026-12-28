Fixed upstream HTTP/2 connections closing when locally generated request-cancellation resets
exceeded ``max_outbound_control_frames`` before Envoy attempted a socket write. These
``RST_STREAM`` frames still count toward ``max_outbound_frames``, which can close the connection
before a write if a larger batch exceeds that limit. This behavior can be reverted by setting
``envoy.reloadable_features.http2_exclude_upstream_local_resets_from_control_flood`` to ``false``.
