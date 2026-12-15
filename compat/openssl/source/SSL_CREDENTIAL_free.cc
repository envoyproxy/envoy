#include <openssl/ssl.h>

// SSL_CREDENTIAL_new_x509() never creates a credential, so there is nothing to free.
extern "C" void SSL_CREDENTIAL_free(SSL_CREDENTIAL*) {}
