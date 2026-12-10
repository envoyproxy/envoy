Fixed the dynamic module listener filter reaching the accepted socket after the module continued the filter chain with
success from ``envoy_dynamic_module_on_listener_filter_scheduled`` or
``envoy_dynamic_module_on_listener_filter_http_callout_done``. Such a continue runs at once and can move the socket and
the stream info out to the new connection, so a later listener filter callback in the same hook, such as
``envoy_dynamic_module_callback_listener_filter_get_remote_address``, dereferenced a null pointer. The callbacks that read
or change the socket, the stream info, the filter state or the dynamic metadata now return their failure value after
that continue. A continue from inside ``envoy_dynamic_module_on_listener_filter_on_accept`` or
``envoy_dynamic_module_on_listener_filter_on_data`` is unchanged, since Envoy applies it after the hook returns while
``envoy.reloadable_features.listener_filter_reentrant_continue_guard`` is on.
