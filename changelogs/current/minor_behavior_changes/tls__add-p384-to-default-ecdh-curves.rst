Added ``P-384`` to the default
:ref:`ecdh_curves <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.ecdh_curves>`
for both upstream and downstream TLS connections (including FIPS builds), as the least preferred
curve. An upstream TLS 1.2 connection that uses the default curves can now be established with a
server whose certificate has an ECDSA P-384 key, and a server that has both an RSA and an ECDSA
P-384 certificate may now present the ECDSA certificate on such a connection. A peer that only
offers P-384 can now negotiate a key exchange. This behavior can be reverted by setting the runtime
guard ``envoy.reloadable_features.p384_default_ecdh_curves`` to ``false``, or per TLS context by
setting ``ecdh_curves``.
