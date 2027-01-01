The dynamic module access logger now returns what its ABI documents from four callbacks.
``envoy_dynamic_module_callback_access_logger_get_filter_state`` returns a filter state value, a
bytes value as stored and any other object as its serialized string, and
``envoy_dynamic_module_callback_access_logger_get_trace_id`` and
``envoy_dynamic_module_callback_access_logger_get_span_id`` return the IDs of the active span, where
all three always returned false.
``envoy_dynamic_module_callback_access_logger_get_upstream_remote_address`` returns the remote
address that the upstream connection reached, as ``%UPSTREAM_REMOTE_ADDRESS%`` does, where it
returned the selected host's address, and so returned an address when none was recorded, as after a
failed connect. The selected host's address stays available through the ``UpstreamAddress``
attribute.
