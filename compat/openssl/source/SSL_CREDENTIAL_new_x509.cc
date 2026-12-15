#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so this returns a placeholder that can't be used in a
// handshake. The other SSL_CREDENTIAL functions accept it and succeed, so that a TLS context can
// still build its credentials, but SSL_add1_credential() fails. So certificate selection works as
// it did before SSL_CREDENTIAL while envoy.reloadable_features.tls_certificate_selection_v2 is
// disabled, and handshakes fail when it's enabled.
extern "C" SSL_CREDENTIAL* SSL_CREDENTIAL_new_x509(void) {
  static char placeholder;
  return reinterpret_cast<SSL_CREDENTIAL*>(&placeholder);
}
