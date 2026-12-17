Added :ref:`close_notify_drain_timeout
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.close_notify_drain_timeout>` to bound how long a TLS
connection waits for the peer ``close_notify`` after one has been sent. If the peer does not answer within the timeout, the
connection is
force-closed. Prevents indefinite connection leaks when talking to TLS servers that do not echo ``close_notify`` (permitted by TLS 1.3
one-way closure semantics).
