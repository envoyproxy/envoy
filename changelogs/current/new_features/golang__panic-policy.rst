Added :ref:`panic_policy <envoy_v3_api_field_extensions.filters.http.golang.v3alpha.Config.panic_policy>`
to the Go HTTP filter. With ``CONTINUE``, a recovered panic in the plugin continues the stream
instead of sending a ``500`` local reply, the plugin is not called again for that stream, and the
new ``panic_continued`` counter is incremented.
