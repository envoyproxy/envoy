HTTP filter manager now tracks ``decodeComplete()`` and ``encodeComplete()`` as explicit
``FilterCallState`` phases after clearing the preceding callback's call-state and ``EndOfStream``
flags. Calling ``addDecodedData()`` or ``addEncodedData()`` inside ``decodeComplete()`` or
``encodeComplete()`` now triggers an ``ENVOY_BUG`` and rejects the stream, calling
``addDecodedTrailers()`` or ``addEncodedTrailers()`` trips the ``EndOfStream`` assertion, and
synchronously calling ``continueDecoding()`` or ``continueEncoding()`` from a completion callback
trips the completion re-entrancy assertion.
