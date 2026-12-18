#include <openssl/ssl.h>
#include <ossl.h>

#include "CRYPTO_BUFFER.h"
#include "SSL_CREDENTIAL.h"

extern "C" int SSL_CREDENTIAL_set1_cert_chain(SSL_CREDENTIAL* credential,
                                              CRYPTO_BUFFER* const* certs, size_t num_certs) {
  if (num_certs == 0) {
    return 0;
  }

  bssl::UniquePtr<X509> leaf;
  bssl::UniquePtr<STACK_OF(X509)> intermediates{sk_X509_new_null()};
  if (!intermediates) {
    return 0;
  }
  for (size_t i = 0; i < num_certs; i++) {
    const unsigned char* der = certs[i]->data;
    bssl::UniquePtr<X509> cert{ossl.ossl_d2i_X509(nullptr, &der, static_cast<long>(certs[i]->len))};
    if (!cert || der != certs[i]->data + certs[i]->len) {
      return 0;
    }
    if (i == 0) {
      leaf = std::move(cert);
    } else if (sk_X509_push(intermediates.get(), cert.get()) == 0) {
      return 0;
    } else {
      cert.release(); // The stack took ownership
    }
  }

  credential->leaf = std::move(leaf);
  credential->intermediates = std::move(intermediates);
  return 1;
}
