#include <openssl/ssl.h>
#include <ossl.h>
#include "log.h"
#include "sigalg_from_nids.h"


/*
 * https://github.com/google/boringssl/blob/098695591f3a2665fccef83a3732ecfc99acdcdd/src/include/openssl/ssl.h#L4390
 *
 * https://www.openssl.org/docs/man3.0/man3/SSL_get_peer_signature_nid.html
 * https://www.openssl.org/docs/man3.0/man3/SSL_get_peer_signature_type_nid.html
 */
uint16_t SSL_get_peer_signature_algorithm(const SSL *ssl) {
  int peer_sig_dgst_nid;
  int peer_sig_pkey_nid;

  if(!ossl.ossl_SSL_get_peer_signature_nid((SSL*)ssl, &peer_sig_dgst_nid)) {
    return 0;
  }

  if(!ossl.ossl_SSL_get_peer_signature_type_nid((SSL*)ssl, &peer_sig_pkey_nid)) {
    return 0;
  }

  uint16_t sigalg = sigalg_from_nids(peer_sig_pkey_nid, peer_sig_dgst_nid);
  if (sigalg != 0) {
    return sigalg;
  }

  bssl_compat_warn("%s() : peer_sig_dgst_nid=%04x, peer_sig_pkey_nid=0x%04x",
                          __func__, peer_sig_dgst_nid, peer_sig_pkey_nid);

  return 0;
}
