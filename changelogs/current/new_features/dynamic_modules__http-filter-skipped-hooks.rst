Added the optional ``envoy_dynamic_module_on_http_filter_config_get_skipped_hooks`` event hook,
through which a dynamic module HTTP filter configuration names the response headers, request body,
request trailers, response body, response trailers and stream complete hooks that its filters keep
as a no-op. Envoy then does not call those hooks, and goes on with the stream as if they had
returned ``Continue``, which saves a call into the module for the response headers, each body
chunk, each set of trailers and each stream end. A module without the hook keeps every call. The
Rust SDK exposes it as ``HttpFilterConfig::skipped_hooks``, which skips nothing by default, and its
``mock`` feature adds ``assert_skipped_hooks_are_no_ops`` to check a filter against it in tests.
