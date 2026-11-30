An upstream connection whose pre-bind socket options or bind failed no longer connects to the
remote host before it closes. It used to connect from a source address the kernel picked. This
behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.client_connection_skip_connect_after_local_error`` to ``false``.
