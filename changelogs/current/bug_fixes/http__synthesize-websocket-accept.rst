Fixed HTTP/1.1 WebSocket upgrades proxied to an HTTP/2 or HTTP/3 upstream as an
`RFC 8441 <https://www.rfc-editor.org/rfc/rfc8441>`_ extended ``CONNECT``: the ``101 Switching
Protocols`` made from the upstream's ``200`` now carries the ``sec-websocket-accept`` matching the
client's ``sec-websocket-key``, which `RFC 6455 <https://www.rfc-editor.org/rfc/rfc6455>`_ clients
require. An accept sent by the upstream is kept. This change can be reverted by setting
``envoy.reloadable_features.http1_synthesize_websocket_accept`` to ``false``.
