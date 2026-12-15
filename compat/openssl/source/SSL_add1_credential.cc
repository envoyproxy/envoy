#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_add1_credential(SSL*, const SSL_CREDENTIAL*) { return 0; }
