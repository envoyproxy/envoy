#include <openssl/ssl.h>
#include <ossl.h>

extern "C" SSL_CTX* SSL_set_SSL_CTX(SSL* ssl, const SSL_CTX* ctx) {
  return ossl.ossl_SSL_set_SSL_CTX(ssl, const_cast<SSL_CTX*>(ctx));
}
