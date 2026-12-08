A read or a write that fails with ``ECONNABORTED``, which the host returns on a connection it
aborted, now closes the connection as a reset, like ``ECONNRESET``, on plaintext and TLS sockets.
On Linux the kernel returns it on a socket it aborted with a RST to the peer, such as by
``SOCK_DESTROY``, ``ss -K`` or ``bpf_sock_destroy()``. Such a connection used to close as an
ordinary remote close, so the TCP proxy closed the other leg with a FIN and the far peer read a
clean end of stream. It now reports the ``RemoteReset`` detected close type, and the TCP proxy
resets the other leg and sets the ``UR`` response flag for an aborted upstream. This behavior can
be reverted by setting the runtime guard
``envoy.reloadable_features.report_connection_aborted_as_reset`` to ``false``.
