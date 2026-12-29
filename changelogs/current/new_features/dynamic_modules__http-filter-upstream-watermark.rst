Added ``envoy_dynamic_module_on_http_filter_upstream_above_write_buffer_high_watermark`` and
``envoy_dynamic_module_on_http_filter_upstream_below_write_buffer_low_watermark``, which an HTTP
dynamic module filter configuration enables with
``envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark``, so a filter that
injects request data can stop while the upstream is backed up. The Rust SDK exposes them.
