#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set_private_key_method(SSL_CREDENTIAL*,
                                                     const SSL_PRIVATE_KEY_METHOD*) {
  return 0;
}
