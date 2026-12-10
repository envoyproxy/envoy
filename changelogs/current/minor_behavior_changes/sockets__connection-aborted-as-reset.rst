A read or a write that fails with ``ECONNABORTED``, which the host returns on a connection it
aborted, now closes the connection as a reset, like ``ECONNRESET``.
On Linux the kernel returns it on a socket it aborted, such as by ``SOCK_DESTROY``, ``ss -K`` or
``bpf_sock_destroy()``, and an aborted socket in a connected state sends the peer a RST. Such a
connection used to close as an ordinary remote close, so the TCP proxy closed the other connection
with a FIN and its peer read a clean end of stream. It now reports the ``RemoteReset`` detected
close type. On a direct TCP proxy connection an aborted upstream sets the ``UR`` response flag
and, on Linux, resets the downstream connection, and on Linux an aborted downstream resets the
upstream connection while ``envoy.reloadable_features.propagate_downstream_rst_to_upstream`` is
on. While ``envoy.reloadable_features.tcp_upstream_no_error_reset_after_end_stream`` is on, an
HTTP stream over a TCP upstream that the host aborts after its end of stream now ends with a
connection termination rather than a reset without an error. On TLS sockets the change also needs ``envoy.reloadable_features.ssl_socket_report_connection_reset``. Every
guard this note names is on by default. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.report_connection_aborted_as_reset`` to ``false``.
