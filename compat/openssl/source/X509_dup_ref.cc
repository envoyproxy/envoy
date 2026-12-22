#include <openssl/x509.h>

extern "C" X509* X509_dup_ref(const X509* obj) {
  X509* ref = const_cast<X509*>(obj);
  if (ref != nullptr) {
    X509_up_ref(ref);
  }
  return ref;
}
