Fixed a null pointer dereference when signing a QUIC handshake for a filter chain whose TLS context
is not yet ready (for example, after an in-place listener update or SDS update between certificate
selection and signing). The affected handshake now fails cleanly and increments
``downstream_context_secrets_not_ready``.
