#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

extern "C" void SSL_CREDENTIAL_free(SSL_CREDENTIAL* credential) {
  if (credential == nullptr || --credential->references > 0) {
    return;
  }
  ossl.ossl_CRYPTO_free_ex_data(BSSL_COMPAT_CREDENTIAL_EX_INDEX, credential, &credential->ex_data);
  delete credential;
}
