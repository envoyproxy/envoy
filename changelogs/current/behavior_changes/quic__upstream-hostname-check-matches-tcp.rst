HTTP/3 upstream connections now check the server certificate's identity the same way as TLS over TCP. They no longer
require the certificate to carry a DNS SAN matching the SNI on top of the configured validation. Use
:ref:`auto_sni_san_validation
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.auto_sni_san_validation>` or
:ref:`match_typed_subject_alt_names
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.match_typed_subject_alt_names>`
to check the server identity. Envoy logs a warning at startup for HTTP/3 clusters that validate the server certificate
against a trusted CA without any identity check. This allows server certificates with only a URI SAN, such as an X.509
SVID, over HTTP/3. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.quic_upstream_hostname_check_matches_tcp`` to ``false``.
