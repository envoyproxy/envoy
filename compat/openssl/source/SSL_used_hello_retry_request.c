#include <openssl/ssl.h>


/*
 * https://github.com/google/boringssl/blob/main/include/openssl/ssl.h (SSL_used_hello_retry_request)
 *
 * OpenSSL does not expose whether a handshake used a HelloRetryRequest, so this always returns
 * zero.
 */
int SSL_used_hello_retry_request(const SSL *ssl) {
  (void)ssl;
  return 0;
}
