#include <openssl/x509.h>
#include <ossl.h>

extern "C" long X509_get_pathlen(const X509* x509) {
  return ossl.ossl_X509_get_pathlen(const_cast<X509*>(x509));
}
