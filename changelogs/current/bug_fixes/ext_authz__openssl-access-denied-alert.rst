Fixed CVE-2026-146568 by no longer exiting the Envoy process when
``SSL_send_fatal_alert()`` is called in OpenSSL builds. A denied authorization
request in an ``ext_authz`` filter with ``send_tls_alert_on_denial`` enabled now
closes the connection with a ``close_notify`` alert instead. OpenSSL does not
offer the ability to send custom alert codes, so the alert still differs from
the ``access_denied`` alert sent in BoringSSL builds.

