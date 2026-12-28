Added the ``envoy_dynamic_module_callback_http_filter_config_set_rejection_message`` callback,
through which a dynamic module HTTP filter sets a message that Envoy includes in its error when the
module refuses a configuration. The Rust SDK exposes it as
``EnvoyHttpFilterConfig::set_rejection_message``.
