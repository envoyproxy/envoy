#include <openssl/ssl.h>
#include <ossl.h>

void SSL_CTX_set_info_callback(SSL_CTX* ctx, void (*cb)(const SSL* ssl, int type, int value)) {
#ifdef ossl_SSL_CTX_set_info_callback
  return ossl_SSL_CTX_set_info_callback(ctx, cb);
#else
  return ossl.ossl_SSL_CTX_set_info_callback(ctx, cb);
#endif
}
