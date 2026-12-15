#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so no credential is ever selected. See
// SSL_CREDENTIAL_new_x509().
extern "C" const SSL_CREDENTIAL* SSL_get0_selected_credential(const SSL*) { return nullptr; }
