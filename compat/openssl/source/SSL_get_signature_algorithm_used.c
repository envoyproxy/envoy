#include <openssl/ssl.h>
#include <ossl.h>
#include "sigalg_from_nids.h"


/*
 * https://github.com/google/boringssl/blob/main/include/openssl/ssl.h (SSL_get_signature_algorithm_used)
 *
 * https://www.openssl.org/docs/man3.0/man3/SSL_get_signature_nid.html
 * https://www.openssl.org/docs/man3.0/man3/SSL_get_signature_type_nid.html
 *
 * Unlike BoringSSL, OpenSSL keeps the value after the handshake.
 */
uint16_t SSL_get_signature_algorithm_used(const SSL *ssl) {
  int sig_dgst_nid;
  int sig_pkey_nid;

  if(!ossl.ossl_SSL_get_signature_nid((SSL*)ssl, &sig_dgst_nid)) {
    return 0;
  }

  if(!ossl.ossl_SSL_get_signature_type_nid((SSL*)ssl, &sig_pkey_nid)) {
    return 0;
  }

  return sigalg_from_nids(sig_pkey_nid, sig_dgst_nid);
}
