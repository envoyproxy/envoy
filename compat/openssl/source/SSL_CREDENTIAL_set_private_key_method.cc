#include <openssl/ssl.h>

// Private key methods aren't supported, as with SSL_CTX_set_private_key_method(), so a credential
// can only have a private key. See SSL_CREDENTIAL.h.
extern "C" int SSL_CREDENTIAL_set_private_key_method(SSL_CREDENTIAL*,
                                                     const SSL_PRIVATE_KEY_METHOD*) {
  return 0;
}
