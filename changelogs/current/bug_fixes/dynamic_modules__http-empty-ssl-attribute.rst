Fixed ``envoy_dynamic_module_callback_http_filter_get_attribute_string`` returning true with an
empty value for a TLS connection string attribute, such as ``ConnectionSubjectPeerCertificate`` or
``ConnectionSha256PeerCertificateDigest``, on a connection whose peer sent no certificate, while
the attribute getter of every other dynamic module category returns false for the same attribute.
It now returns false for an empty value. The Go and C++ SDKs already read such a value as absent,
so the change reaches modules built with the Rust SDK and modules that call the ABI directly.
This behavioral change can be temporarily reverted by setting runtime guard
``envoy.reloadable_features.dynamic_modules_http_empty_ssl_attribute_absent`` to ``false``.
