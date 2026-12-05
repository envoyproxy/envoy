Fixed TLS certificates that are configured inline rather than as SDS secrets, and loaded with
``filename``, ``inline_string`` or ``environment_variable``, all being named
``unnamed_cert_e3b0c442``. The certificates of a TLS context therefore shared a single
:ref:`ssl.certificate.<cert_name>.expiration_unix_time_seconds <config_listener_stats_certs>`
gauge. The generated name now hashes the file path, the inline string or the name of the
environment variable, like it already hashed ``inline_bytes``. Certificates loaded with ``pkcs12``,
previously named ``unnamed_cert_``, are named the same way. This changes the names of the gauges of
these certificates. This behavior can be reverted by setting runtime guard
``envoy.reloadable_features.tls_distinct_unnamed_certificate_names`` to ``false``.
