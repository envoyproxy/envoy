dynamic modules: added ``envoy_dynamic_module_callback_http_span_is_sampled`` to get whether a span
is sampled, exposed as ``EnvoySpan::is_sampled``, ``Span.IsSampled`` and ``Span::isSampled`` in the
Rust, Go and C++ SDKs.
