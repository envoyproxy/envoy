#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set1_cert_chain(SSL_CREDENTIAL*, CRYPTO_BUFFER* const*, size_t) {
  return 0;
}
