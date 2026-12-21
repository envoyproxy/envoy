#include <openssl/evp.h>
#include <ossl.h>

extern "C" EVP_PKEY_CTX* EVP_PKEY_CTX_new(const EVP_PKEY* pkey, ENGINE* e) {
  return ossl.ossl_EVP_PKEY_CTX_new(const_cast<EVP_PKEY*>(pkey), e);
}
