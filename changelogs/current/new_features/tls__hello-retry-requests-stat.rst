Added the ``ssl.hello_retry_requests.<curve>`` counter to the :ref:`TLS statistics <config_listener_stats_tls>`,
which counts the TLS 1.3 handshakes that needed a HelloRetryRequest because the client's first
ClientHello had no key share for the curve that was negotiated. With ``ssl.curves.<curve>``, it
tells how often the client's and server's curve preferences don't match, which costs a round trip.
