Fixed the HTTP/1 :ref:`stateful header formatter
<envoy_v3_api_field_config.core.v3.Http1ProtocolOptions.HeaderKeyFormat.stateful_formatter>` being ignored for
headers Envoy builds itself: local replies and direct responses on the downstream side, and upstream requests
that arrived over HTTP/2. They were always written in lowercase; they are now formatted the same way as headers
the formatter did not see on decode, so the preserve case formatter's ``formatter_type_on_envoy_headers`` setting
applies to them. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.http1_stateful_formatter_on_generated_headers`` to false.
