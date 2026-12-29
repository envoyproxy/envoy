#include <openssl/x509.h>
#include <ossl.h>

extern "C" int X509_CRL_verify(const X509_CRL* crl, const EVP_PKEY* pkey) {
  return ossl.ossl_X509_CRL_verify(const_cast<X509_CRL*>(crl), const_cast<EVP_PKEY*>(pkey));
}
