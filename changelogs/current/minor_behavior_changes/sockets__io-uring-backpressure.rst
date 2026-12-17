io_uring: paused sockets stop receiving after an in-flight read delivers data. A persistent receive
is canceled if ``enable_multishot_receive`` is active. Envoy retains bytes already received and
delivers EOF for a paused TCP half-close after reads resume and buffered data drains. Early close
notifications remain available while paused.
