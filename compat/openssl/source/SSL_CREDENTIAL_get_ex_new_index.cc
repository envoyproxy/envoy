#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

extern "C" int SSL_CREDENTIAL_get_ex_new_index(long argl, void* argp, CRYPTO_EX_unused*,
                                               CRYPTO_EX_dup*, CRYPTO_EX_free* free_func) {
  return ossl.ossl_CRYPTO_get_ex_new_index(BSSL_COMPAT_CREDENTIAL_EX_INDEX, argl, argp, nullptr,
                                           nullptr, free_func);
}
