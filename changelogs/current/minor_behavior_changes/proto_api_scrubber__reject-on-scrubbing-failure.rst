The :ref:`proto API scrubber filter <config_http_filters_proto_api_scrubber>` now rejects a
request with ``INVALID_ARGUMENT``, and a response with ``INTERNAL``, when the message cannot be
scrubbed. Previously the original message was forwarded unmodified, so a client could get a
restricted request field to the upstream by sending a payload the scrubber could not parse, such
as a message field encoded with a non length-delimited wire type.
