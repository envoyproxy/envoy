#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so no credential can be created.
extern "C" SSL_CREDENTIAL* SSL_CREDENTIAL_new_x509(void) { return nullptr; }
