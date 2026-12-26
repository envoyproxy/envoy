Fixed the Rust SDK ``CatchUnwind`` listener filter wrapper to close the socket when a nested hook
panics during ``on_accept``, ``on_data``, ``on_http_callout_done`` or ``on_scheduled``, even if the
outer hook returns normally, which is what a panic in ``max_read_bytes`` answered from inside one of
them does. ``on_accept`` and ``on_data`` also return ``StopIteration``. Before this change such a
panic poisoned the wrapper but left the connection accepted and the socket open.
