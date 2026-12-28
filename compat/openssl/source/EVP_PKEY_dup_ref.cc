#include <openssl/evp.h>

extern "C" EVP_PKEY* EVP_PKEY_dup_ref(const EVP_PKEY* obj) {
  EVP_PKEY* ref = const_cast<EVP_PKEY*>(obj);
  if (ref != nullptr) {
    EVP_PKEY_up_ref(ref);
  }
  return ref;
}
