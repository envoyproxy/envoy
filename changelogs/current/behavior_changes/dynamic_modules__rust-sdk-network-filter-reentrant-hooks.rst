Changed the Rust SDK of the dynamic modules network filter to take a shared reference in every
hook. Envoy can call a hook of a network filter again from inside another one, for example
``on_event`` from a hook that closes the connection with an aborting close type, or ``on_write``
and the write buffer watermark hooks from a hook that writes, but the SDK handed each hook a
``&mut self``, so the nested hook made a second mutable reference to the same module filter while
the first was live, which is undefined behavior. ``NetworkFilter::on_new_connection``, ``on_read``,
``on_write``, ``on_event``, ``on_http_callout_done``, ``on_destroy``, ``on_scheduled``,
``on_above_write_buffer_high_watermark``, ``on_below_write_buffer_low_watermark``,
``on_write_buffer_drained`` and ``on_timer_fired`` now take ``&self``. This breaks the source of
a module that implements the trait. It changes those signatures and keeps the state that its
hooks change in a ``Cell`` or a ``RefCell``, and it holds
no borrow of that state across a call that can run a hook, since a nested hook that finds the
state borrowed panics.
