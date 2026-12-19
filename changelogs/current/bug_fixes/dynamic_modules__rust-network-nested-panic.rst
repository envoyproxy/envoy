Fixed the Rust SDK ``CatchUnwind`` network filter wrapper to close the connection when a nested
hook panics during ``on_new_connection``, ``on_read``, ``on_write``, ``on_http_callout_done``,
``on_scheduled``, ``on_timer_fired`` or ``on_write_buffer_drained``, even if the outer hook returns
normally. The status hooks also return ``StopIteration``.
