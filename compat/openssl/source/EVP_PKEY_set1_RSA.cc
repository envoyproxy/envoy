#include <openssl/evp.h>
#include <ossl.h>

extern "C" int EVP_PKEY_set1_RSA(EVP_PKEY* pkey, const RSA* key) {
  return ossl.ossl_EVP_PKEY_set1_RSA(pkey, const_cast<RSA*>(key));
}
