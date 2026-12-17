io_uring: paused sockets stop receiving once in-flight receives complete. If
``enable_multishot_receive`` is active, the persistent receive is canceled when data arrives while
paused, so a paused socket may still fill a few provided buffers. Envoy retains bytes already
received. EOF for a paused TCP half-close is delivered after reads resume and buffered data drains,
instead of as a write event when close events are disabled. Early close notifications for a peer
FIN remain available while paused. A peer reset is reported after reads resume or on the next write.
