Fixed an HTTP dynamic module turning a header-only request or response into one with an empty body.
``envoy_dynamic_module_callback_http_append_body`` with no data, on a buffered body before any body
was buffered, still added an empty buffer, which makes the filter manager pass the headers on with
``end_stream`` false and an empty last data frame, so an HTTP/1 upstream or downstream received the
message with ``Transfer-Encoding: chunked``. From a hook of the other direction, the same empty
append made the filter manager send a 502 local reply. An empty append now changes nothing.
This behavioral change can be temporarily reverted by setting runtime guard
``envoy.reloadable_features.dynamic_modules_skip_empty_buffered_append`` to ``false``.
