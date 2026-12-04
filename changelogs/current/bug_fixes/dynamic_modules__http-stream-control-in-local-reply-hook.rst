Fixed the dynamic module HTTP filter acting on a module's request to send a response, reset the stream, recreate the
stream, send an immediate go away, continue the filter chain or append to a buffered body from inside
``envoy_dynamic_module_on_http_filter_local_reply`` or ``envoy_dynamic_module_on_http_filter_stream_complete``. The first
hook runs with a local reply already in progress, where the filter manager asserts that no other one starts, and the
second runs after the stream has completed. The filter now drops those calls, as it already did after
``envoy_dynamic_module_on_http_filter_destroy``. A module that wants to reset the stream from the local reply hook
returns ``ContinueAndResetStream``. A graceful go away is not dropped.
