Fixed TLS certificates that are configured inline rather than as SDS secrets, and loaded with
``filename``, ``inline_string`` or ``environment_variable``, all being named
``unnamed_cert_e3b0c442``. The certificates of a TLS context therefore shared a single
:ref:`expiration gauge <config_listener_stats_certs>`,
``ssl.certificate.<cert_name>.expiration_unix_time_seconds``. The generated name now hashes the
loaded certificate chain for every data source type, as it
already did for ``inline_bytes``. Certificates loaded with ``pkcs12``, previously named
``unnamed_cert_``, are named after a hash of the loaded PKCS#12 data. This changes the names of the
gauges of these certificates. This behavior can be reverted by setting runtime guard
``envoy.reloadable_features.tls_distinct_unnamed_certificate_names`` to ``false``. The names can
also be configured with the new :ref:`name
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsCertificate.name>` field of
``TlsCertificate`` and :ref:`name
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.name>` field of
``CertificateValidationContext``, which take precedence over the SDS secret name. The
:ref:`/certs <operations_admin_interface_certs>` admin output now shows the name of each certificate
in the new :ref:`name <envoy_v3_api_field_admin.v3.CertificateDetails.name>` field.
