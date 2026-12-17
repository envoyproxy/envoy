io_uring: sockets with ``enable_multishot_receive`` now pause receiving after data arrives while
reads are disabled. They retain bytes already received and deliver EOF for a paused TCP half-close
after reads resume and buffered data drains. Early close notifications remain available while paused.
