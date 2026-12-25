Fixed a bug where a cleanly completed HTTP/2 server stream (such as an HTTP/2 ``CONNECT`` tunnel whose upstream
closed gracefully) with buffered response data pending client ``WINDOW_UPDATE`` frames was immediately reset
with ``INTERNAL_ERROR`` and data loss. Envoy now preserves the clean reset reason and defers emitting
``RST_STREAM(NO_ERROR)`` until ``END_STREAM`` has been sent on the wire (bounded by ``stream_flush_timeout``
and the overload manager; operators exposing Envoy to untrusted downstreams with ``stream_idle_timeout: 0s``
should configure ``stream_flush_timeout`` explicitly). This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.http2_defer_no_error_reset_until_flush`` to ``false``.
