The dynamic module cert validator now keeps the verify mode its module returns from
``envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode`` on a downstream TLS context, where it
replaced that mode with one derived from ``require_client_certificate`` alone. The listener's setting
can only add ``SSL_VERIFY_PEER`` and ``SSL_VERIFY_FAIL_IF_NO_PEER_CERT`` to the module's mode. A
listener whose module returns both flags now rejects a client that sends no certificate, which
completed the handshake before when ``require_client_certificate`` was unset. A module that returns
``SSL_VERIFY_NONE`` now gets no client certificate request, unless the listener requires one, where
the validator used to request one with ``SSL_VERIFY_PEER``. A module that returns only
``SSL_VERIFY_FAIL_IF_NO_PEER_CERT`` also gets ``SSL_VERIFY_PEER``, since BoringSSL ignores the first
flag without the second.
