Fixed the Rust SDK ``CatchUnwind`` network filter wrapper to close the connection when a nested
hook panics during ``on_new_connection``, ``on_read``, ``on_write``, ``on_http_callout_done``,
``on_scheduled``, ``on_timer_fired`` or ``on_write_buffer_drained``, even if the outer hook returns
normally. The status hooks also return ``StopIteration``.
Panics in ``on_event`` while the connection is open, or in the write-buffer watermark hooks,
schedule a connection close, including notifications raised outside the wrapper's own data-path
or asynchronous callbacks. An enclosing callback can close the connection sooner without closing
it again when the scheduled event runs. Panic closes use ``Abort`` to discard pending writes
instead of waiting for the peer to drain buffered output.
