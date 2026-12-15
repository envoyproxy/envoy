#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so the placeholder credential can't be used in a handshake.
// See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_add1_credential(SSL*, const SSL_CREDENTIAL*) { return 0; }
