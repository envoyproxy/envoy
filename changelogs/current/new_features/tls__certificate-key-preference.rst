Added the runtime guard ``envoy.reloadable_features.tls_certificate_key_preference``, default
``false``. When set to ``true``, a listener with :ref:`multiple certificates
<arch_overview_ssl_cert_select>`, including a QUIC listener, selects, of the certificates that the
client supports, the first in this order of keys: ECDSA with P-521, ECDSA with P-384, RSA with
3072-bit or larger keys, ECDSA with P-256, other key types such as Ed25519, and RSA with smaller
keys, with larger RSA keys first. A server name can then have a certificate for each key type and
size, rather than one for each key type. A client only supports an RSA certificate if it offers a
TLS 1.3 signature algorithm for it, or for TLS 1.2 and earlier, an RSA cipher suite. QUIC clients
are assumed to support RSA. If the client supports none of the certificates, the first one is used.
