#include <openssl/ssl.h>
#include <openssl/bytestring.h>


/*
 * https://commondatastorage.googleapis.com/chromium-boringssl-docs/ssl.h.html#SSL_serialize_capabilities
 *
 * Capabilities are for BoringSSL's handshake hints, which a split handshake uses, and OpenSSL has
 * nothing like them. This fails, as it does for a caller that cannot make them, which makes the
 * handshake as it is without hints.
 */
int SSL_serialize_capabilities(const SSL *ssl, CBB *out) {
  (void)ssl;
  (void)out;
  return 0;
}
