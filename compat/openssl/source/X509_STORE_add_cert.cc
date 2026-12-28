#include <openssl/x509.h>
#include <ossl.h>

extern "C" int X509_STORE_add_cert(X509_STORE* store, const X509* x509) {
  return ossl.ossl_X509_STORE_add_cert(store, const_cast<X509*>(x509));
}
