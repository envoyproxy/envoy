#include <openssl/evp.h>
#include <ossl.h>

extern "C" int EVP_DigestVerifyInit(EVP_MD_CTX* ctx, EVP_PKEY_CTX** pctx, const EVP_MD* type,
                                    ENGINE* e, const EVP_PKEY* pkey) {
  return ossl.ossl_EVP_DigestVerifyInit(ctx, pctx, type, e, const_cast<EVP_PKEY*>(pkey));
}
