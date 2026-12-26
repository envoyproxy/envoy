#include <openssl/ssl.h>
#include <ossl.h>

extern "C" int SSL_set_session(SSL* ssl, const SSL_SESSION* session) {
  return ossl.ossl_SSL_set_session(ssl, const_cast<SSL_SESSION*>(session));
}
