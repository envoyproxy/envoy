#include <openssl/x509.h>
#include <ossl.h>

extern "C" uint32_t X509_get_extension_flags(const X509* x509) {
  return ossl.ossl_X509_get_extension_flags(const_cast<X509*>(x509));
}
