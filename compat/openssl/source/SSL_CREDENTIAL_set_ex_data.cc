#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set_ex_data(SSL_CREDENTIAL*, int, void*) { return 0; }
