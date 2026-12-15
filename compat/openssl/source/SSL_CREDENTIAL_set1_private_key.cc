#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set1_private_key(SSL_CREDENTIAL*, EVP_PKEY*) { return 0; }
