#include <openssl/x509.h>
#include <ossl.h>

extern "C" uint32_t X509_get_key_usage(const X509* x509) {
  return ossl.ossl_X509_get_key_usage(const_cast<X509*>(x509));
}
