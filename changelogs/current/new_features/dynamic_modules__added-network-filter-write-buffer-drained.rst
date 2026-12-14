Added ``Network::Connection::writeBufferLength()``, and the
``envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length`` and
``envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events`` network filter
ABI callbacks with the optional ``envoy_dynamic_module_on_network_filter_write_buffer_drained``
event, so a dynamic-module network filter can tell when everything written to its connection has
reached the transport socket. The event is delivered from the worker's dispatcher, so it never
runs inside another callback of the same filter. Filters that don't enable the event pay nothing
per write. The Rust, Go and C++ SDKs expose both callbacks and the event. ``writeBufferLength()``
is a new pure virtual method, so out-of-tree ``Network::Connection`` implementations must add it.
