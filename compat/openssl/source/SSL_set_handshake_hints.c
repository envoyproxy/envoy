#include <openssl/ssl.h>


/*
 * https://commondatastorage.googleapis.com/chromium-boringssl-docs/ssl.h.html#SSL_set_handshake_hints
 *
 * Handshake hints are for a split handshake, which OpenSSL has no equivalent of. Nothing makes
 * hints here (SSL_serialize_capabilities fails), so this is only called by a caller which has them
 * from elsewhere, and it fails rather than ignore them.
 */
int SSL_set_handshake_hints(SSL *ssl, const uint8_t *hints, size_t hints_len) {
  (void)ssl;
  (void)hints;
  (void)hints_len;
  return 0;
}
