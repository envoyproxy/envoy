Changed the Rust SDK of the dynamic modules transport socket to take a shared reference in every
hook. Envoy can call a hook of a transport socket again from inside another one, for example
``on_do_write`` from ``on_connected`` after the module calls ``flush_write_buffer`` or raises the
connected event, but the SDK handed each hook a ``&mut self``, so the nested hook made a second
mutable reference to the same module socket while the first was live, which is undefined behavior.
``TransportSocket::on_set_callbacks``, ``on_connected``, ``on_do_read``, ``on_do_write``,
``on_close`` and ``start_secure_transport`` now take ``&self``. This breaks the source of a module
that implements the trait. It changes those signatures and keeps the state that its hooks change in
a ``Cell`` or a ``RefCell``, and it holds no borrow of that state across a call that can run a
hook, since a nested hook that finds the state borrowed panics.
