Added the ``envoy_dynamic_module_callback_http_filter_config_disable_hooks`` callback, through
which a dynamic module HTTP filter configuration disables, while Envoy creates it, the response
headers, request body, request trailers, response body, response trailers and stream complete hooks
that its filters keep as a no-op. Envoy then does not call those hooks, and goes on with the stream
as if they had returned ``Continue``, which saves a call into the module for the response headers,
each body chunk, each set of trailers and each stream end. The Rust SDK exposes it as
``EnvoyHttpFilterConfig::disable_hooks``, and its ``mock`` feature adds
``assert_disabled_hooks_are_no_ops`` to check a filter against a set of hooks in tests.
