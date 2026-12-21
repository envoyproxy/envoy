Fix: `GHSA-cgpp-6xcr-2533 <https://github.com/envoyproxy/envoy/security/advisories/GHSA-cgpp-6xcr-2533>`_

The :ref:`SPIFFE certificate validator
<envoy_v3_api_msg_extensions.transport_sockets.tls.v3.SPIFFECertValidatorConfig>` now disables
downstream TLS session resumption when it uses a ``trust_bundles`` file, which is reloaded in place
when modified, or a ``workload_trust_domain``, which selects the trust bundle per connection, since
the session ID context reflects neither. This change can be temporarily reverted by setting the
runtime guard ``envoy.reloadable_features.spiffe_validator_disable_resumption_for_dynamic_trust``
to ``false``.
