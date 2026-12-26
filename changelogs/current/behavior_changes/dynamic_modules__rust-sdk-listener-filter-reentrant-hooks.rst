Changed the Rust SDK of the dynamic modules listener filter to take a shared reference in every
hook. Envoy answers ``EnvoyListenerFilter::max_read_bytes`` with the module's own
``ListenerFilter::max_read_bytes`` hook on the same filter, so a hook that asks Envoy for the limit
runs another hook of the filter it is already in, but the SDK handed each hook a ``&mut self``, so
the nested hook made a second mutable reference to the same module filter while the first was live,
which is undefined behavior. ``ListenerFilter::on_accept``, ``on_data``, ``max_read_bytes``,
``on_close``, ``on_http_callout_done`` and ``on_scheduled`` now take ``&self``. This breaks the
source of a module that implements the trait. It changes those signatures and keeps the state that
its hooks change in a ``Cell`` or a ``RefCell``, and it holds no borrow of that state across a call
that can run a hook, since a nested hook that finds the state borrowed panics.
