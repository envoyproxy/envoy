If an abortive connection closure is requested on a user-space socket while
there is pending data in the receive queue, subsequent calls to read() will read
the pending data before delivering ``ECONNRESET``. This behavioral change can be
temporarily reverted by setting the runtime guard
``envoy.reloadable_features.user_space_socket_read_pending_data_before_rst`` to
``false``.
