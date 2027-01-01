Added ``envoy_dynamic_module_callback_http_inject_request_data`` and
``envoy_dynamic_module_callback_http_inject_response_data`` so an HTTP dynamic module can send body
data to the filters after it from outside the filter chain, such as from a scheduled event, to end a
stream whose headers hook returned ``ContinueAndDontEndStream`` or to pass on body data it held with
``StopIterationNoBuffer``. The Rust, Go and C++ SDKs expose both.
