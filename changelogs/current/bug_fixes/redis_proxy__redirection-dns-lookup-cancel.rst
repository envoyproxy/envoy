Fixed a use-after-free in the :ref:`Redis proxy <config_network_filters_redis_proxy>` with
:ref:`enable_redirection <envoy_v3_api_field_extensions.filters.network.redis_proxy.v3.RedisProxy.ConnPoolSettings.enable_redirection>`
and
:ref:`dns_cache_config <envoy_v3_api_field_extensions.filters.network.redis_proxy.v3.RedisProxy.ConnPoolSettings.dns_cache_config>`.
While a ``MOVED`` or ``ASK`` redirection waited for the DNS lookup of its target host, the
connection pool kept a pointer to the upstream request that had received the redirection, which
the upstream client had already freed. Cancelling the request in that state, e.g. because the
downstream connection closed, or tearing down the connection pool called into the freed request.
The cancel also left the DNS lookup in place, so its completion could answer a downstream request
that no longer existed. The pool now drops that pointer, cancels the DNS lookup together with the
request, and fails a request that is still waiting for its DNS lookup when the connection pool goes
away.
