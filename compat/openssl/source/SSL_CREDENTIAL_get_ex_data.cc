#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

extern "C" void* SSL_CREDENTIAL_get_ex_data(const SSL_CREDENTIAL* credential, int index) {
  return ossl.ossl_CRYPTO_get_ex_data(&credential->ex_data, index);
}
