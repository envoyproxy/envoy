#include <openssl/bio.h>

extern "C" BIO* BIO_dup_ref(const BIO* obj) {
  BIO* ref = const_cast<BIO*>(obj);
  if (ref != nullptr) {
    BIO_up_ref(ref);
  }
  return ref;
}
