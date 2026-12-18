#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

extern "C" int SSL_CREDENTIAL_set_ex_data(SSL_CREDENTIAL* credential, int index, void* arg) {
  return ossl.ossl_CRYPTO_set_ex_data(&credential->ex_data, index, arg);
}
