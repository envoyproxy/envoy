#include <openssl/ssl.h>

#include "SSL_CREDENTIAL.h"

extern "C" const SSL_CREDENTIAL* SSL_get0_selected_credential(const SSL* ssl) {
  return bssl_compat_selected_credential(ssl);
}
