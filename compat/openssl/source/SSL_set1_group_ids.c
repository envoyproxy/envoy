#include <openssl/ssl.h>
#include <ossl.h>

#include "group_ids.h"


/*
 * https://commondatastorage.googleapis.com/chromium-boringssl-docs/ssl.h.html#SSL_set1_group_ids
 *
 * SSL_set1_group_ids is SSL_CTX_set1_group_ids for one connection.
 */
int SSL_set1_group_ids(SSL *ssl, const uint16_t *group_ids, size_t num_group_ids) {
  int nids[num_group_ids];
  if (!group_ids_to_nids(group_ids, num_group_ids, nids)) {
    return 0;
  }
  return ossl.ossl_SSL_set1_groups(ssl, nids, num_group_ids);
}
