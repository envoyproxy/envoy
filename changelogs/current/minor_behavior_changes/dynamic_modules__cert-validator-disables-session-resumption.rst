The :ref:`dynamic module certificate validator
<envoy_v3_api_msg_extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig>`
now disables downstream TLS session resumption. A resumed session does not ask the module to verify
the client certificate again, so a client that the module accepted once could reconnect after the
module stopped accepting its certificate, or on a connection whose server name or filter state the
module would not accept. Every downstream connection that uses the validator now takes a full
handshake.
