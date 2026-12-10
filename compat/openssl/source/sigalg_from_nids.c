#include <openssl/ssl.h>
#include <ossl.h>
#include "sigalg_from_nids.h"


uint16_t sigalg_from_nids(int pkey_nid, int dgst_nid) {
  static const struct {
    int pkey_nid;
    int dgst_nid;
    uint16_t sigalg;
  }
  sigalgs[] = {
    { NID_rsaEncryption, NID_sha1,   SSL_SIGN_RSA_PKCS1_SHA1   },
    { NID_rsaEncryption, NID_sha256, SSL_SIGN_RSA_PKCS1_SHA256 },
    { NID_rsaEncryption, NID_sha384, SSL_SIGN_RSA_PKCS1_SHA384 },
    { NID_rsaEncryption, NID_sha512, SSL_SIGN_RSA_PKCS1_SHA512 },

    { NID_rsassaPss, NID_sha256, SSL_SIGN_RSA_PSS_RSAE_SHA256 },
    { NID_rsassaPss, NID_sha384, SSL_SIGN_RSA_PSS_RSAE_SHA384 },
    { NID_rsassaPss, NID_sha512, SSL_SIGN_RSA_PSS_RSAE_SHA512 },

    { NID_X9_62_id_ecPublicKey, NID_sha1, SSL_SIGN_ECDSA_SHA1 },
    { NID_X9_62_id_ecPublicKey, NID_sha256, SSL_SIGN_ECDSA_SECP256R1_SHA256 },
    { NID_X9_62_id_ecPublicKey, NID_sha384, SSL_SIGN_ECDSA_SECP384R1_SHA384 },
    { NID_X9_62_id_ecPublicKey, NID_sha512, SSL_SIGN_ECDSA_SECP521R1_SHA512 },

    { NID_ED25519, NID_undef, SSL_SIGN_ED25519 },
  };

  for(int i = 0; i < (sizeof(sigalgs) / sizeof(sigalgs[0])); i++) {
    if ((sigalgs[i].dgst_nid == dgst_nid)) {
      if ((sigalgs[i].pkey_nid == NID_undef) || (sigalgs[i].pkey_nid == pkey_nid)) {
        return sigalgs[i].sigalg;
      }
    }
  }

  return 0;
}
