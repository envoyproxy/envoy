#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. The placeholder credential accepts the key, without using it.
// See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set1_private_key(SSL_CREDENTIAL*, EVP_PKEY*) { return 1; }
