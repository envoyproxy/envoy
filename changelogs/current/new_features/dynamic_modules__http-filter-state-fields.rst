Added ``envoy_dynamic_module_callback_http_get_filter_state_field_string`` and
``envoy_dynamic_module_callback_http_get_filter_state_field_int`` so HTTP dynamic modules can
read individual string and signed integer fields from stream filter state objects without
serializing the objects. Both getters are available in the Go and Rust SDKs.
