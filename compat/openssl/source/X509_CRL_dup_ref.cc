#include <openssl/x509.h>

extern "C" X509_CRL* X509_CRL_dup_ref(const X509_CRL* obj) {
  X509_CRL* ref = const_cast<X509_CRL*>(obj);
  if (ref != nullptr) {
    X509_CRL_up_ref(ref);
  }
  return ref;
}
