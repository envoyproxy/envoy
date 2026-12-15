#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so the placeholder credential stores no data. See
// SSL_CREDENTIAL_new_x509().
extern "C" void* SSL_CREDENTIAL_get_ex_data(const SSL_CREDENTIAL*, int) { return nullptr; }
