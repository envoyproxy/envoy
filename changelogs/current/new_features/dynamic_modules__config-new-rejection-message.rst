Added ``envoy_dynamic_module_callback_http_filter_config_new_set_rejection_message``, with which a
dynamic module HTTP filter sets a rejection message for a filter configuration or a per-route
configuration that it refuses. Envoy appends the message to the error it reports, so that it
reaches the xDS rejection, the admin config dump and the logs. The Rust SDK adds
``set_http_filter_config_new_rejection_message``, and the Go SDK adds the
``shared.HttpFilterConfigRejection`` error for a filter's configuration factory to return. The
message must not contain secrets. A module that does not set one is rejected with the same error as
before.
