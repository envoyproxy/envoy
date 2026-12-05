Fixed a bug where clear-text bytes written to a connection but not yet sent were held back and sent
encrypted, after the TLS handshake, when the connection was switched to secure transport, for
example by the ``starttls`` transport socket. The connection now writes these bytes before it
switches. The switch is now refused when the connection is not open, when the bytes cannot all be
written, and when the connection is still connecting with bytes buffered. This behavior can be
reverted by setting runtime guard
``envoy.reloadable_features.flush_clear_text_before_secure_transport`` to ``false``.
