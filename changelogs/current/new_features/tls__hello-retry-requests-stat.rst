Added the ``ssl.hello_retry_requests.<curve>`` counter to the :ref:`TLS statistics <config_listener_stats_tls>`,
which counts the TLS 1.3 handshakes that needed a HelloRetryRequest, sent by a listener or received
by a cluster. A listener sends one when the client's first ClientHello had no key share for the key
exchange group that was negotiated, so with ``ssl.curves.<curve>`` it tells how often the client's
and the listener's key exchange preferences don't match, which costs a round trip.
