Skip request parsing when an eligible JSON request carries a non-identity ``content-encoding``
(such as ``gzip`` or ``zstd``), counting it in ``request_unsupported_content_encoding`` rather than
holding and parsing compressed bytes (which previously rejected strict endpoints with a 400 or
buffered best-effort routes before passing them through). This mirrors response handling; place
Envoy's downstream decompressor filter ahead of ``ai_protocol_manager`` to inspect compressed
requests. Also exclude framed ``application/grpc-web-text+json`` and streaming
``application/stream+json`` media types from unframed unary JSON request and response matching.
