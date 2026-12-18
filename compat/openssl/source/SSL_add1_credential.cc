#include <openssl/ssl.h>

#include "SSL_CREDENTIAL.h"

extern "C" int SSL_add1_credential(SSL* ssl, const SSL_CREDENTIAL* credential) {
  return bssl_compat_add_credential(ssl, const_cast<SSL_CREDENTIAL*>(credential)) ? 1 : 0;
}
