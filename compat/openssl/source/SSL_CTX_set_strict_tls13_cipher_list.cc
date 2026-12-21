#include <openssl/ssl.h>
#include <ossl.h>

#include <string>

extern "C" int SSL_CTX_set_strict_tls13_cipher_list(SSL_CTX* ctx, const char* list) {
  if (!list || !*list || !ossl.ossl_SSL_CTX_set_ciphersuites(ctx, list)) {
    return 0;
  }

  // OpenSSL silently skips unknown names in mixed lists. Compare the effective TLS 1.3
  // suites in order, using the native stack because the BoringSSL shim filters them out.
  auto* ciphers = reinterpret_cast<STACK_OF(SSL_CIPHER)*>(ossl.ossl_SSL_CTX_get_ciphers(ctx));
  std::string effective;
  for (int i = 0; i < sk_SSL_CIPHER_num(ciphers); ++i) {
    const SSL_CIPHER* cipher = sk_SSL_CIPHER_value(ciphers, i);
    if (SSL_CIPHER_get_min_version(cipher) == TLS1_3_VERSION) {
      if (!effective.empty()) {
        effective += ':';
      }
      effective += SSL_CIPHER_get_name(cipher);
    }
  }
  return effective == list;
}
