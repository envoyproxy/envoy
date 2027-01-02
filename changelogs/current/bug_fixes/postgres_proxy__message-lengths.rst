Fixed the Postgres proxy decoder to stop decoding a connection when a message length is smaller than
the length field itself, or when a variable length value extends past the end of its message.
Previously the decoder kept buffering data for such messages or read past the message boundary.
