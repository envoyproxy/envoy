#include <openssl/ssl.h>
#include <ossl.h>

#include "group_ids.h"


/*
 * https://commondatastorage.googleapis.com/chromium-boringssl-docs/ssl.h.html#SSL_CTX_set1_group_ids
 *
 * SSL_CTX_set1_group_ids configures the supported groups using IANA TLS
 * group IDs (uint16_t). This is the reverse mapping of SSL_get_curve_id.
 */
int SSL_CTX_set1_group_ids(SSL_CTX *ctx, const uint16_t *group_ids, size_t num_group_ids) {
  int nids[num_group_ids];
  if (!group_ids_to_nids(group_ids, num_group_ids, nids)) {
    return 0;
  }
  return ossl.ossl_SSL_CTX_set1_groups(ctx, nids, num_group_ids);
}
