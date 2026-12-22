Added the ``envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice``,
``envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice`` and
``envoy_dynamic_module_callback_network_filter_buffer_slice_delete`` network filter ABI callbacks,
so a dynamic-module network filter can take ownership of buffered bytes and free them later on any
thread. A slice Envoy allocated, as the default socket does for its reads, moves to the module
without a copy, and a slice Envoy does not own is copied first. Handing the bytes back to Envoy
still copies them. The Rust SDK exposes them as
``take_read_buffer_front_slice`` and ``take_write_buffer_front_slice``, which return an
``EnvoyBufferSlice`` that frees the slice when dropped.
