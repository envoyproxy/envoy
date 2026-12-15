#include <openssl/ssl.h>

// OpenSSL has no SSL_CREDENTIAL API, so there is no ex_data, but the index is valid, so that the
// placeholder credentials can be built. See SSL_CREDENTIAL_new_x509().
extern "C" int SSL_CREDENTIAL_get_ex_new_index(long, void*, CRYPTO_EX_unused*, CRYPTO_EX_dup*,
                                               CRYPTO_EX_free*) {
  return 0;
}
