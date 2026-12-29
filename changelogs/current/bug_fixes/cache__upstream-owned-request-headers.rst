Fixed a use-after-free in the cache filter. The upstream request passed the downstream request headers to the
upstream stream by reference. When a client disconnected while a response was being inserted into the cache,
the upstream stream kept running and read the freed headers when the upstream response completed.
