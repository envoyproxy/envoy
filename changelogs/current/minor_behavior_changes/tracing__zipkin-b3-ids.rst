The Zipkin tracer now rejects B3 trace, span, and parent span IDs that contain leading whitespace,
a ``0x`` prefix, or an embedded NUL byte. This applies to both the single ``b3`` header and separate
``x-b3-*`` headers.
