When a user-space socket calls ``close()`` while unread bytes remain in its
receive buffer (and
``envoy.reloadable_features.enable_send_rst_on_user_space_socket`` and
``envoy.reloadable_features.user_space_socket_read_pending_data_before_rst`` are
enabled), the peer socket now observes a TCP-style reset. For both unread-data
and explicit abortive closes, already-queued data is drained before returning
``ECONNRESET`` on read and ``write()`` returns ``ECONNRESET``, or if the closing
side had already called ``shutdown(SHUT_WR)``, read preserves clean ``EOF`` and
``write()`` returns ``EPIPE``. All of these changes can be temporarily reverted
by setting the runtime guard
``envoy.reloadable_features.user_space_socket_rst_on_unread_data`` to ``false``.
