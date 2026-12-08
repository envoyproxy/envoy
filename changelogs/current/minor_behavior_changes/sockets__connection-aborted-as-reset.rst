A read or a write that fails with ``ECONNABORTED``, which the host returns on a connection it
aborted, now closes the connection as a reset, like ``ECONNRESET``, on plaintext and TLS sockets.
On Linux the kernel returns it on a socket it aborted, such as by ``SOCK_DESTROY``, ``ss -K`` or
``bpf_sock_destroy()``, and an aborted socket in a connected state sends the peer a RST. Such a
connection used to close as an ordinary remote close, so the TCP proxy closed the downstream
connection with a FIN when its upstream was aborted, and the client read a clean end of stream. It
now reports the ``RemoteReset`` detected close type, and the TCP proxy resets the downstream
connection and sets the ``UR`` response flag. On TLS sockets the change also needs
``envoy.reloadable_features.ssl_socket_report_connection_reset``, which is on by default. This
behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.report_connection_aborted_as_reset`` to ``false``.
