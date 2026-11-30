Fixed the HTTP/1 :ref:`stateful header formatter
<envoy_v3_api_field_config.core.v3.Http1ProtocolOptions.HeaderKeyFormat.stateful_formatter>` being ignored for
header maps it did not decode: local replies and direct responses, requests that arrived over HTTP/2 or HTTP/3
and are sent to an HTTP/1 upstream, and responses from an HTTP/2 or HTTP/3 upstream sent to an HTTP/1 downstream.
They were always written in lowercase; they are now formatted the same way as headers the formatter did not see
on decode, so the preserve case formatter's ``formatter_type_on_envoy_headers`` setting applies to them. This
behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.http1_stateful_formatter_on_generated_headers`` to false.
