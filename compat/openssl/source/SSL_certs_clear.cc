#include <openssl/ssl.h>
#include <ossl.h>

#include "SSL_CREDENTIAL.h"

// As in BoringSSL, this also removes the credentials added with SSL_add1_credential().
extern "C" void SSL_certs_clear(SSL* ssl) {
  ossl.ossl_SSL_certs_clear(ssl);
  bssl_compat_clear_credentials(ssl);
}
