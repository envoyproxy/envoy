#include <openssl/x509.h>
#include <ossl.h>

extern "C" int X509_set_pubkey(X509* x509, const EVP_PKEY* pkey) {
  return ossl.ossl_X509_set_pubkey(x509, const_cast<EVP_PKEY*>(pkey));
}
