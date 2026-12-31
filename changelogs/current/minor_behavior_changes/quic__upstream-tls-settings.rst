Upstream QUIC (HTTP/3) connections now apply the
:ref:`ecdh_curves <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.ecdh_curves>`,
:ref:`signature_algorithms <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.signature_algorithms>`
and :ref:`compliance_policies <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.compliance_policies>`
of the cluster's TLS context, and setting
:ref:`max_session_keys <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.max_session_keys>`
to 0 disables session resumption on them, as on TLS connections over TCP. Previously they ignored
these settings, used the TLS library's defaults and always allowed session resumption. With
``ecdh_curves`` unset, they now use Envoy's default groups. These match the TLS library's defaults,
except in FIPS builds, which no longer offer X25519, or when
``envoy.reloadable_features.pqc_default_ecdh_curves`` or
``envoy.reloadable_features.p384_default_ecdh_curves`` is set to ``false``.
Upstream HTTP/3 handshakes that only succeeded because these settings were ignored now fail, for
example with a CNSA compliance policy and a server that signs with SHA-256.
This change can be reverted by setting runtime guard
``envoy.reloadable_features.quic_upstream_apply_tls_settings`` to ``false``; the guard is evaluated
when a cluster's transport socket factory is created, so flipping it does not affect existing
clusters until the factory is rebuilt.
