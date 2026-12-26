#include <openssl/ssl.h>
#include <openssl/ssl3.h>
#include <ossl.h>

/*
 * BoringSSL clamps out-of-range values into [512, SSL3_RT_MAX_PLAIN_LENGTH]
 * and always returns one. OpenSSL's SSL_CTX_set_max_send_fragment() instead
 * rejects out-of-range values with zero. Callers must see BoringSSL's
 * behaviour, so clamp before forwarding and forward the clamped value.
 */
extern "C" int SSL_CTX_set_max_send_fragment(SSL_CTX* ctx, size_t max_send_fragment) {
  if (max_send_fragment < 512) {
    max_send_fragment = 512;
  }
  if (max_send_fragment > SSL3_RT_MAX_PLAIN_LENGTH) {
    max_send_fragment = SSL3_RT_MAX_PLAIN_LENGTH;
  }

  return ossl.ossl_SSL_CTX_set_max_send_fragment(ctx, max_send_fragment);
}
