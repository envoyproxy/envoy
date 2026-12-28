#pragma once

#include <openssl/ssl.h>
#include <stddef.h>
#include <stdint.h>

// Maps IANA TLS group IDs (uint16_t), as BoringSSL's SSL_CTX_set1_group_ids and SSL_set1_group_ids
// take them, to OpenSSL NIDs, which its SSL_CTX_set1_groups and SSL_set1_groups take. Returns 0 if
// a group ID is not known, and else 1.
#ifdef __cplusplus
extern "C" {
#endif
int group_ids_to_nids(const uint16_t* group_ids, size_t num_group_ids, int* nids);
#ifdef __cplusplus
}
#endif
