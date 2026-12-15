#include <openssl/ssl.h>

#include "SSL_CREDENTIAL.h"

extern "C" int SSL_CREDENTIAL_set1_private_key(SSL_CREDENTIAL* credential, EVP_PKEY* key) {
  if (key == nullptr) {
    return 0;
  }
  EVP_PKEY_up_ref(key);
  credential->private_key.reset(key);
  return 1;
}
