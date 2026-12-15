Skip request parsing when an eligible JSON request carries a non-identity ``content-encoding``
(such as ``gzip`` or ``zstd``), counting it in ``request_unsupported_content_encoding`` rather than
rejecting compressed bytes with a 400 (mirroring response handling; place the decompressor filter
ahead of ``ai_protocol_manager`` to inspect compressed requests). Also exclude framed
``application/grpc-web-text+json`` and streaming ``application/stream+json`` media types from
unframed unary JSON request and response matching.
