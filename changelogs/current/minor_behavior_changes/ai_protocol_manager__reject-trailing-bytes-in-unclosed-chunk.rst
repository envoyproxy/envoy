Changed ``ai_protocol_manager`` to reject a request body as soon as non whitespace bytes follow the
root JSON value. Previously such a body was rejected only at end of stream, with the error
``feed() called after JSON document completed``. It is now rejected on the chunk that carries the
bytes, with ``trailing bytes after root value``.
