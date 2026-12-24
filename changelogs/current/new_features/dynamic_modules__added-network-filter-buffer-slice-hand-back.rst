Added the ``envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice`` and
``envoy_dynamic_module_callback_network_filter_inject_write_buffer_slice`` network filter ABI
callbacks, so a dynamic-module network filter can hand a slice it took back to Envoy and inject a
range of it into the read or write filter chain after the filter. When they return true Envoy owns
the slice and frees it. Envoy may lend the range to its buffers without a copy, today a range of at
least 4 KiB that is also at least a quarter of the slice, and copies any other. The Rust SDK exposes
them as ``inject_read_buffer_slice`` and ``inject_write_buffer_slice``, which return the slice when
Envoy does not take it.
