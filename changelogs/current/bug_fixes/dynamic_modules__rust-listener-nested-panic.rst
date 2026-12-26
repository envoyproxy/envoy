Fixed the Rust SDK ``CatchUnwind`` listener filter wrapper leaving a connection accepted, or open
until the listener filter timeout, after some panics. A panic in ``max_read_bytes`` answered from
inside ``on_accept``, ``on_data``, ``on_http_callout_done`` or ``on_scheduled`` now fails that hook
too, even if it returns normally, and a panic in ``max_read_bytes`` outside of them schedules the
close. The wrapper now also ends the listener filter chain when it closes the socket, so a panic in
``on_http_callout_done`` or ``on_scheduled`` no longer leaves the connection to the timeout.
