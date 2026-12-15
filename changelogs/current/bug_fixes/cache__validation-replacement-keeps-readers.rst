Fixed the ``cache_v2`` filter so that a validation response which replaces the cached response, or a
``304`` that makes it uncacheable, no longer frees the cache entry while earlier cache hits are still
reading it. Those requests keep reading the response they were given, while the validating request
and later requests are served by a new cache session.
