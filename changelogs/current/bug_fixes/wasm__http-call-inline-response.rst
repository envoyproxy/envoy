Fixed a Wasm ``dispatch_http_call`` that completed with a response before returning, for example
with a local reply from an upstream HTTP filter of the target cluster, or a ``503`` for no healthy
upstream. The dispatch failed with ``InternalFailure`` and the response was dropped, so
``on_http_call_response`` was never called. The dispatch now succeeds and the response is delivered
to ``on_http_call_response`` once the current callback returns. This behavioral change can be
temporarily reverted by setting runtime guard
``envoy.reloadable_features.wasm_http_call_deliver_inline_response`` to ``false``.
