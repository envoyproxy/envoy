Added ``envoy_dynamic_module_callback_access_logger_get_filter_state_field_string`` and
``envoy_dynamic_module_callback_access_logger_get_filter_state_field_number`` for dynamic module
access loggers. They read a string or integer field of a filter state object without serializing
it, from either the logged stream's filter state or that of the connection used by its selected
upstream attempt. The Rust SDK exposes them as ``LogContext::get_filter_state_field_string`` and
``LogContext::get_filter_state_field_number``.
