Fixed the upstream codec filter dropping a high watermark raised before the connection pool has
attached an upstream stream, for example by ``ext_proc`` pushing back on its gRPC side stream while
it still holds the request headers. The watermark is now applied once the stream is attached, and a
low watermark cancels a pending one, so a later low watermark no longer resumes a stream that was
never paused, which failed the ``read_disable_count_ > 0`` assertion in the HTTP/2 codec.
