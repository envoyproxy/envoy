Added :ref:`glitch_threshold <envoy_v3_api_field_config.core.v3.Http2ProtocolOptions.glitch_threshold>`
to keep a glitch score on downstream HTTP/2 connections. The score sums the stream resets and split
header blocks a client causes that leave the connection open, of the kinds that
:ref:`HTTP/2 glitch score <arch_overview_http2_glitch_score>` lists. When it
reaches about three quarters of the threshold, Envoy drains the connection and increments the
``http2.glitch_drain`` counter if that starts a drain. When it reaches the threshold, Envoy resets
the streams that would receive more, sends a ``GOAWAY`` frame with ``ENHANCE_YOUR_CALM``, closes the
connection and increments the ``http2.glitch_flood`` counter. If not set, no score is kept.
