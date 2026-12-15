When a user-space socket calls ``close()`` while unread bytes remain in its
receive buffer, the peer socket now observes a TCP-style reset (draining any
already-queued data before returning ``ECONNRESET`` on read and returning
``ECONNRESET`` on write, or preserving clean ``EOF`` on read and returning
``EPIPE`` on write if the closing side had already called
``shutdown(SHUT_WR)``). This behavioral change can be temporarily reverted by
setting the runtime guard
``envoy.reloadable_features.user_space_socket_rst_on_unread_data`` to ``false``.
