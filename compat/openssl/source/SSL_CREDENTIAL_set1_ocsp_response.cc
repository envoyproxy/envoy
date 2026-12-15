#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API. The placeholder credential accepts the response, without
// using it. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_set1_ocsp_response(SSL_CREDENTIAL*, CRYPTO_BUFFER*) { return 1; }
