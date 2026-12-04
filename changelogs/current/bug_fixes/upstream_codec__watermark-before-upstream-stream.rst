Fixed a crash in the upstream codec filter when a watermark is raised on the upstream filter chain
before the connection pool has attached an upstream stream. An upstream HTTP filter such as
``ext_proc`` can push back (via its gRPC side stream) while it still holds the request headers,
before ``onPoolReady``. The watermark handlers now defer the ``readDisable`` until the stream is
established, and a low watermark cancels a pending deferred high instead of resuming a stream that
was never paused.
