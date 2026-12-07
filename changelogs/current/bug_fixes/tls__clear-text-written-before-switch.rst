Fixed a bug where switching a connection to secure transport, for example with ``starttls``,
would encrypt buffered clear-text bytes instead of sending them before the TLS handshake. The
connection now writes those bytes before switching. It refuses the switch if it is not open, the
bytes cannot all be written, a write is already in progress with bytes still buffered, a write
filter requests the switch on the same connection while its filter chain still holds bytes, or a
callback requests the switch again during the flush. It also refuses while still connecting with
bytes buffered, including writes held by a Happy Eyeballs connection before it picks an attempt.
The dynamic module callbacks for switching downstream and upstream transport can now write to the
socket and run module hooks before returning. This behavior can be reverted by setting runtime
guard ``envoy.reloadable_features.flush_clear_text_before_secure_transport`` to ``false``.
