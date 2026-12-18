#include <openssl/x509.h>
#include <ossl.h>

extern "C" STACK_OF(X509)* X509_chain_up_ref(const STACK_OF(X509)* chain) {
  // OpenSSL returns an empty stack for a null chain, BoringSSL returns null.
  if (chain == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<STACK_OF(X509)*>(
      ossl_X509_chain_up_ref(const_cast<ossl_STACK_OF(ossl_X509)*>(
          reinterpret_cast<const ossl_STACK_OF(ossl_X509)*>(chain))));
}
