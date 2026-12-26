#include <openssl/bio.h>
#include <ossl.h>

#include "custom_bio.h"

extern "C" void BIO_meth_free(BIO_METHOD* meth) {
  // Drop the registry entry (if any) before freeing so that, if the allocator
  // hands the same address to a later BIO_meth_new(), the stale entry is not
  // mistaken for the new method. Built-in methods are not in the registry so
  // the erase is a no-op for them.
  UserFuncs::remove(meth);
  ossl.ossl_BIO_meth_free(meth);
}
