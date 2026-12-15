#include <openssl/ssl.h>

#include "CRYPTO_BUFFER.h"
#include "SSL_CREDENTIAL.h"

extern "C" int SSL_CREDENTIAL_set1_ocsp_response(SSL_CREDENTIAL* credential,
                                                 CRYPTO_BUFFER* response) {
  if (response == nullptr) {
    credential->has_ocsp_response = false;
    credential->ocsp_response.clear();
    return 1;
  }
  credential->ocsp_response.assign(response->data, response->data + response->len);
  credential->has_ocsp_response = true;
  return 1;
}
