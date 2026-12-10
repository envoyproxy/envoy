``ai_protocol_manager``: the ``envoy.ai.binding.request`` filter state is now resolved by the AI
Protocol Manager when the request headers arrive, not by the transcoder. It has to be set by an
HTTP filter ahead of the AI Protocol Manager; one an AI filter writes in the chain is no longer
read. A value that does not parse is rejected with a ``500`` on every chain, not only one with a
transcoder, and is counted by ``ai_protocol_manager.request_binding_error`` instead of
``transcoder.unresolved``.
