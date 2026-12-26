Added the runtime guard ``envoy.reloadable_features.tls_certificate_key_preference``, default
``false``. When set to ``true``, a listener with :ref:`multiple certificates
<arch_overview_ssl_cert_select>`, including a QUIC listener, selects, of the certificates that the
client supports, the one whose key comes first in the :ref:`default order of key types
<envoy_v3_api_field_extensions.transport_sockets.tls.cert_selectors.default_selector.v3.Config.key_type_priority>`.
A server name can then have a certificate for each key type and size, rather than one for each key
type. A client only supports an RSA certificate if it offers a TLS 1.3 signature algorithm for it,
or for TLS 1.2 and earlier, an RSA cipher suite. QUIC clients are assumed to support RSA. If the
client supports none of the certificates, the first one is used. The order can be configured by
setting :ref:`custom_tls_certificate_selector
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.custom_tls_certificate_selector>`
to ``envoy.tls.certificate_selectors.default`` with :ref:`key_type_priority
<envoy_v3_api_field_extensions.transport_sockets.tls.cert_selectors.default_selector.v3.Config.key_type_priority>`,
which uses the key preference regardless of the runtime guard.
