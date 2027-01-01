The OAuth2 filter now encrypts its cookies with AES-256-GCM by default instead of AES-256-CBC, which
is exposed to `CVE-2026-47775
<https://github.com/envoyproxy/envoy/security/advisories/GHSA-396h-jpq4-vc7p>`_. Existing
AES-256-CBC cookies are still accepted, so sessions survive the upgrade. Envoy instances older than
1.35.13, 1.36.9, 1.37.5 or 1.38.3, depending on the release line, cannot read the new cookies. If
such an instance shares its ``hmac_secret`` with upgraded ones, or if you may roll back to such a
version, set the runtime guard ``envoy.reloadable_features.oauth2_use_gcm_encryption`` to ``false``
until every instance is upgraded. This also reverts the behavioral change. To close the CVE
completely, set ``envoy.reloadable_features.oauth2_legacy_cbc_decrypt_compat`` to ``false`` once the
``oauth_legacy_cbc_decrypt`` counter stops increasing.
