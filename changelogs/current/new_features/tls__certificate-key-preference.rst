Added the runtime guard ``envoy.reloadable_features.tls_certificate_selection_v2``, default
``false``. When set to ``true``, a listener with :ref:`multiple certificates
<arch_overview_ssl_cert_select>` selects, of the certificates for the client's server name, the
first that the client can use in this order of keys: ECDSA with P-521, ECDSA with P-384, RSA with
3072-bit or larger keys, ECDSA with P-256, other key types such as Ed25519, and RSA with smaller
keys, with larger RSA keys first. A server name can then have a certificate for each key type and
size, rather than one for each key type. Whether the client can use a certificate is determined from
its ClientHello. If it can use none of the certificates for its server name, the handshake fails,
rather than serving a certificate for another name. A client that sends no server name gets the
first certificate it can use of all the certificates. QUIC listeners, and listeners that set
``signature_algorithms`` or a compliance policy or whose certificates set different ``tls_params``,
use the same order, but select a certificate by the keys that the ClientHello indicates the client
supports, and fall back to another certificate if it supports none of them. QUIC clients are
assumed to support RSA. The OCSP stapling statistics are also counted for listeners with a
:ref:`custom certificate selector
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.custom_tls_certificate_selector>`.
