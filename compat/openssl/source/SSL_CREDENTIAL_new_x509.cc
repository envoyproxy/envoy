#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

extern "C" SSL_CREDENTIAL* SSL_CREDENTIAL_new_x509(void) {
  auto* credential = new ssl_credential_st();
  if (ossl.ossl_CRYPTO_new_ex_data(BSSL_COMPAT_CREDENTIAL_EX_INDEX, credential,
                                   &credential->ex_data) != 1) {
    delete credential;
    return nullptr;
  }
  return credential;
}
