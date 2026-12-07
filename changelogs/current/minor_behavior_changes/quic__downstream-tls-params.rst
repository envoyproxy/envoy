QUIC (HTTP/3) listeners now apply the
:ref:`ecdh_curves <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.ecdh_curves>`
and :ref:`compliance_policies <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.compliance_policies>`
of the matched filter chain's TLS context, like TCP TLS listeners do. They do not apply
:ref:`signature_algorithms <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.signature_algorithms>`
or a compliance policy's restrictions on server signature algorithms yet. Previously QUIC
listeners ignored these settings and used the TLS library's default key-exchange groups
(X25519MLKEM768, X25519, P-256 and P-384). With ``ecdh_curves`` unset, they now use Envoy's default
groups, like TCP TLS listeners. These match the TLS library's defaults, except in FIPS builds,
which no longer accept X25519, or when ``envoy.reloadable_features.pqc_default_ecdh_curves`` or
``envoy.reloadable_features.p384_default_ecdh_curves`` is set to ``false``.
Setting runtime guard ``envoy.reloadable_features.quic_apply_tls_params`` to ``false`` reverts both
the configured settings and the new defaults.
