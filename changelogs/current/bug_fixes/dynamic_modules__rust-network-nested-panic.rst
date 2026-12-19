Fixed the Rust SDK ``CatchUnwind`` network filter wrapper to close the connection and return
``StopIteration`` when a nested hook panics during ``on_new_connection``, ``on_read`` or
``on_write``, even if the outer hook returns normally.
