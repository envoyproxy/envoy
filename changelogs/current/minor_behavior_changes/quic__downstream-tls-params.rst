QUIC (HTTP/3) listeners now apply the
:ref:`ecdh_curves <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.ecdh_curves>`
and :ref:`compliance_policies <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.compliance_policies>`
of the matched filter chain's TLS context, and the default key-exchange groups when ``ecdh_curves`` is
unset, like TCP TLS listeners do. Previously QUIC listeners ignored these settings and used the TLS
library's defaults. This behavior can be reverted by setting runtime guard
``envoy.reloadable_features.quic_apply_tls_params`` to ``false``.
