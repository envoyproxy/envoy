Fix: `GHSA-cgpp-6xcr-2533 <https://github.com/envoyproxy/envoy/security/advisories/GHSA-cgpp-6xcr-2533>`_

Fixed downstream TLS session resumption bypassing changes to client certificate validation. The
digest that scopes resumable sessions to a configuration did not include
:ref:`require_client_certificate
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.DownstreamTlsContext.require_client_certificate>`,
CRLs carried in :ref:`trusted_ca
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.trusted_ca>`, or,
for the :ref:`SPIFFE certificate validator
<envoy_v3_api_msg_extensions.transport_sockets.tls.v3.SPIFFECertValidatorConfig>`, the SAN
matchers, ``allow_expired_certificate``, the trust domain each bundle applies to, and CRLs in the
bundles. With session ticket keys retained across a configuration update, or shared between
listeners, a session established under the previous settings could be resumed without being
validated against the new ones, for example by a client without a certificate after a client
certificate became required. The digest now includes them. It also hashes each setting of the
default certificate validator with its type and length, so that different settings, such as the
same hash in ``verify_certificate_hash`` or ``verify_certificate_spki``, no longer hash the same
bytes. This changes every session context ID once, so a session established before the upgrade
takes a full handshake. This change can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.tls_session_context_id_covers_client_validation`` to ``false``.

Session resumption is now also disabled when the SPIFFE certificate validator uses a
``trust_bundles`` file, which is reloaded in place when modified, or a ``workload_trust_domain``,
which selects the trust bundle per connection, since the session ID context reflects neither. This
behavioral change can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.spiffe_validator_disable_resumption_for_dynamic_trust`` to ``false``.
