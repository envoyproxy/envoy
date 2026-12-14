#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Maps the OpenSSL public key type and digest NIDs of a signature to the
 * BoringSSL SSL_SIGN_* value, or 0 if there is none.
 */
uint16_t sigalg_from_nids(int pkey_nid, int dgst_nid);

#ifdef __cplusplus
}
#endif
