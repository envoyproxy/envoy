A listener with :ref:`multiple certificates <arch_overview_ssl_cert_select>` now selects, of the
certificates that the client supports, the one with the strongest key: ECDSA with P-521 or P-384 and
RSA with 4096-bit or larger keys first, then the weaker RSA 3072, P-256, other key types such as
Ed25519, and smaller RSA keys. A server name can now have a certificate for each key size, rather
than one ECDSA and one RSA certificate. A TLS 1.3 client only gets an RSA certificate, or one with
a key type other than ECDSA and RSA, if it offers a signature algorithm for its key. This behavior
can be reverted by setting the runtime guard
``envoy.reloadable_features.tls_certificate_key_preference`` to ``false``.
