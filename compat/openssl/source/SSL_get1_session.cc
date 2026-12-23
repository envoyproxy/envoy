#include <openssl/ssl.h>
#include <ossl.h>

extern "C" SSL_SESSION* SSL_get1_session(const SSL* ssl) {
  return ossl.ossl_SSL_get1_session(const_cast<SSL*>(ssl));
}
