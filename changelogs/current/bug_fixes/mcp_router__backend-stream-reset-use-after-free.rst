Fixed a use-after-free in the ``mcp_router`` HTTP filter. When a backend stream was reset after the
backend had sent its response headers (for example because the backend closed its connection or the
backend request timeout fired), the filter answered the client from inside the reset callback. That
ended the downstream stream and destroyed the ``Http::MultiStream`` that was still delivering the
callback, which then accessed its freed state. ``Http::MultiStream`` now updates its state before it
calls the stream callbacks and stops a multicast when a callback releases it, so its owner may
release it from any stream callback. Lazy initialization also no longer sends the body of the
synthetic ``initialize`` request after its headers already completed the request, e.g. when the
backend cluster has no healthy host. When the client goes away while a request waits for a backend,
the filter no longer runs the request's completion callback for the backend stream it resets, which
tried to send a response on the downstream stream being destroyed.
