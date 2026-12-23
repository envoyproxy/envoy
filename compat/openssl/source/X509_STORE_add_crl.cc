#include <openssl/x509.h>
#include <ossl.h>

extern "C" int X509_STORE_add_crl(X509_STORE* store, const X509_CRL* crl) {
  return ossl.ossl_X509_STORE_add_crl(store, const_cast<X509_CRL*>(crl));
}
