// Copyright 2018 Google LLC
// Copyright Envoy Project Authors
// SPDX-License-Identifier: Apache-2.0

#include "source/common/jwt/verify.h"

#include "source/common/jwt/check_audience.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "openssl/bn.h"
#include "openssl/curve25519.h"
#include "openssl/ecdsa.h"
#include "openssl/err.h"
#include "openssl/evp.h"
#include "openssl/hmac.h"
#include "openssl/mem.h"
#ifndef ENVOY_SSL_OPENSSL
#include "openssl/mldsa.h"
#endif
#include "openssl/rsa.h"
#include "openssl/sha.h"

namespace Envoy {
namespace JwtVerify {
namespace {

// A convenience inline cast function.
inline const uint8_t* castToUChar(const absl::string_view& str) {
  return reinterpret_cast<const uint8_t*>(str.data());
}

bool verifySignatureRSA(RSA* key, const EVP_MD* md, const uint8_t* signature, size_t signature_len,
                        const uint8_t* signed_data, size_t signed_data_len) {
  if (key == nullptr || md == nullptr || signature == nullptr || signed_data == nullptr) {
    return false;
  }
  bssl::UniquePtr<EVP_PKEY> evp_pkey(EVP_PKEY_new());
  if (EVP_PKEY_set1_RSA(evp_pkey.get(), key) != 1) {
    return false;
  }

  bssl::UniquePtr<EVP_MD_CTX> md_ctx(EVP_MD_CTX_create());
  if (EVP_DigestVerifyInit(md_ctx.get(), nullptr, md, nullptr, evp_pkey.get()) == 1) {
    if (EVP_DigestVerifyUpdate(md_ctx.get(), signed_data, signed_data_len) == 1) {
      if (EVP_DigestVerifyFinal(md_ctx.get(), signature, signature_len) == 1) {
        return true;
      }
    }
  }
  ERR_clear_error();
  return false;
}

bool verifySignatureRSA(RSA* key, const EVP_MD* md, absl::string_view signature,
                        absl::string_view signed_data) {
  return verifySignatureRSA(key, md, castToUChar(signature), signature.length(),
                            castToUChar(signed_data), signed_data.length());
}

bool verifySignatureRSAPSS(RSA* key, const EVP_MD* md, const uint8_t* signature,
                           size_t signature_len, const uint8_t* signed_data,
                           size_t signed_data_len) {
  if (key == nullptr || md == nullptr || signature == nullptr || signed_data == nullptr) {
    return false;
  }
  bssl::UniquePtr<EVP_PKEY> evp_pkey(EVP_PKEY_new());
  if (EVP_PKEY_set1_RSA(evp_pkey.get(), key) != 1) {
    return false;
  }

  bssl::UniquePtr<EVP_MD_CTX> md_ctx(EVP_MD_CTX_create());
  // ``pctx`` is owned by ``md_ctx``, no need to free it separately.
  EVP_PKEY_CTX* pctx;
  if (EVP_DigestVerifyInit(md_ctx.get(), &pctx, md, nullptr, evp_pkey.get()) == 1 &&
      EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) == 1 &&
      EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) == 1 &&
      EVP_DigestVerify(md_ctx.get(), signature, signature_len, signed_data, signed_data_len) == 1) {
    return true;
  }

  ERR_clear_error();
  return false;
}

bool verifySignatureRSAPSS(RSA* key, const EVP_MD* md, absl::string_view signature,
                           absl::string_view signed_data) {
  return verifySignatureRSAPSS(key, md, castToUChar(signature), signature.length(),
                               castToUChar(signed_data), signed_data.length());
}

bool verifySignatureEC(EC_KEY* key, const EVP_MD* md, const uint8_t* signature,
                       size_t signature_len, const uint8_t* signed_data, size_t signed_data_len) {
  if (key == nullptr || md == nullptr || signature == nullptr || signed_data == nullptr) {
    return false;
  }
  bssl::UniquePtr<EVP_MD_CTX> md_ctx(EVP_MD_CTX_create());
  std::vector<uint8_t> digest(EVP_MAX_MD_SIZE);
  unsigned int digest_len = 0;

  if (EVP_DigestInit(md_ctx.get(), md) == 0) {
    return false;
  }

  if (EVP_DigestUpdate(md_ctx.get(), signed_data, signed_data_len) == 0) {
    return false;
  }

  if (EVP_DigestFinal(md_ctx.get(), digest.data(), &digest_len) == 0) {
    return false;
  }

  bssl::UniquePtr<ECDSA_SIG> ecdsa_sig(ECDSA_SIG_new());
  if (!ecdsa_sig) {
    return false;
  }

  bssl::UniquePtr<BIGNUM> ecdsa_sig_r{BN_bin2bn(signature, signature_len / 2, nullptr)};
  bssl::UniquePtr<BIGNUM> ecdsa_sig_s{
      BN_bin2bn(signature + (signature_len / 2), signature_len / 2, nullptr)};

  // Short-circuit evaluation ensures `ECDSA_SIG_set0` is only called if both `BIGNUMs` are valid.
  // On `ECDSA_SIG_set0` success, ownership transfers to `ecdsa_sig`; on failure, `unique_ptrs`
  // clean up.
  if (ecdsa_sig_r == nullptr || ecdsa_sig_s == nullptr ||
      ECDSA_SIG_set0(ecdsa_sig.get(), ecdsa_sig_r.get(), ecdsa_sig_s.get()) == 0) {
    return false;
  }
  ecdsa_sig_r.release();
  ecdsa_sig_s.release();

  if (ECDSA_do_verify(digest.data(), digest_len, ecdsa_sig.get(), key) == 1) {
    return true;
  }

  ERR_clear_error();
  return false;
}

bool verifySignatureEC(EC_KEY* key, const EVP_MD* md, absl::string_view signature,
                       absl::string_view signed_data) {
  return verifySignatureEC(key, md, castToUChar(signature), signature.length(),
                           castToUChar(signed_data), signed_data.length());
}

bool verifySignatureOct(const uint8_t* key, size_t key_len, const EVP_MD* md,
                        const uint8_t* signature, size_t signature_len, const uint8_t* signed_data,
                        size_t signed_data_len) {
  if (key == nullptr || md == nullptr || signature == nullptr || signed_data == nullptr) {
    return false;
  }

  std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
  unsigned int out_len = 0;
  if (HMAC(md, key, key_len, signed_data, signed_data_len, out.data(), &out_len) == nullptr) {
    ERR_clear_error();
    return false;
  }

  if (out_len != signature_len) {
    return false;
  }

  if (CRYPTO_memcmp(out.data(), signature, signature_len) == 0) {
    return true;
  }

  ERR_clear_error();
  return false;
}

bool verifySignatureOct(absl::string_view key, const EVP_MD* md, absl::string_view signature,
                        absl::string_view signed_data) {
  return verifySignatureOct(castToUChar(key), key.length(), md, castToUChar(signature),
                            signature.length(), castToUChar(signed_data), signed_data.length());
}

Status verifySignatureEd25519(absl::string_view key, absl::string_view signature,
                              absl::string_view signed_data) {
  if (signature.length() != ED25519_SIGNATURE_LEN) {
    return Status::JwtEd25519SignatureWrongLength;
  }

  if (ED25519_verify(castToUChar(signed_data), signed_data.length(), castToUChar(signature),
                     castToUChar(key.data())) == 1) {
    return Status::Ok;
  }

  ERR_clear_error();
  return Status::JwtVerificationFail;
}

#ifndef ENVOY_SSL_OPENSSL
// Verifies an ML-DSA signature as RFC 9964 defines it: pure ML-DSA over the JWS signing input,
// with an empty context string.
template <size_t SigLen, typename Key>
Status verifySignatureMlDsaImpl(const Key& key,
                                int (*verify)(const Key*, const uint8_t*, size_t, const uint8_t*,
                                              size_t, const uint8_t*, size_t),
                                absl::string_view signature, absl::string_view signed_data) {
  if (signature.length() != SigLen) {
    return Status::JwtMlDsaSignatureWrongLength;
  }
  if (verify(&key, castToUChar(signature), signature.length(), castToUChar(signed_data),
             signed_data.length(), /*context=*/nullptr, /*context_len=*/0) == 1) {
    return Status::Ok;
  }
  ERR_clear_error();
  return Status::JwtVerificationFail;
}

Status verifySignatureMlDsa(const MLDSA44_public_key& key, absl::string_view signature,
                            absl::string_view signed_data) {
  return verifySignatureMlDsaImpl<MLDSA44_SIGNATURE_BYTES>(key, MLDSA44_verify, signature,
                                                           signed_data);
}

Status verifySignatureMlDsa(const MLDSA65_public_key& key, absl::string_view signature,
                            absl::string_view signed_data) {
  return verifySignatureMlDsaImpl<MLDSA65_SIGNATURE_BYTES>(key, MLDSA65_verify, signature,
                                                           signed_data);
}

Status verifySignatureMlDsa(const MLDSA87_public_key& key, absl::string_view signature,
                            absl::string_view signed_data) {
  return verifySignatureMlDsaImpl<MLDSA87_SIGNATURE_BYTES>(key, MLDSA87_verify, signature,
                                                           signed_data);
}

// The key's alg is the token's: an AKP key always has an alg, and only a key whose alg matches the
// token's is tried. So the parameter set comes from the key alone.
Status verifySignatureAKP(const Jwks::Pubkey& jwk, absl::string_view signature,
                          absl::string_view signed_data) {
  return absl::visit(
      [&](const auto& key) { return verifySignatureMlDsa(*key, signature, signed_data); },
      jwk.mldsa_key_);
}
#endif

bool thumbprintMismatch(const Jwt& jwt, const Jwks::Pubkey& jwk) {
  if (!jwt.x5t_s256_.empty() && !jwk.x5t_s256_.empty()) {
    return jwt.x5t_s256_ != jwk.x5t_s256_;
  }
  if (!jwt.x5t_.empty() && !jwk.x5t_.empty()) {
    return jwt.x5t_ != jwk.x5t_;
  }
  return false;
}

} // namespace

Status verifyJwtWithoutTimeChecking(const Jwt& jwt, const Jwks& jwks) {
  // Verify signature
  std::string signed_data = jwt.header_str_base64url_ + '.' + jwt.payload_str_base64url_;
  bool kid_alg_matched = false;
  for (const auto& jwk : jwks.keys()) {
    // If kid is specified in JWT, JWK with the same kid is used for
    // verification.
    // If kid is not specified in JWT, try all JWK.
    if (!jwt.kid_.empty() && !jwk->kid_.empty() && jwk->kid_ != jwt.kid_) {
      continue;
    }
    // Without a kid, the certificate thumbprint selects the key the same way.
    if (jwt.kid_.empty() && thumbprintMismatch(jwt, *jwk) &&
        Runtime::runtimeFeatureEnabled("envoy.reloadable_features.jwt_authn_select_key_by_x5t")) {
      continue;
    }

    // The same alg must be used.
    if (!jwk->alg_.empty() && jwk->alg_ != jwt.alg_) {
      continue;
    }
    // ML-DSA is only verified with an AKP key, and an AKP key only verifies ML-DSA. An AKP key
    // always has an alg, so the check above already ties it to its own parameter set.
    if ((jwk->kty_ == "AKP") != isMlDsaAlg(jwt.alg_)) {
      continue;
    }
    kid_alg_matched = true;

    if (jwk->kty_ == "EC") {
      const EVP_MD* md;
      if (jwt.alg_ == "ES384") {
        md = EVP_sha384();
      } else if (jwt.alg_ == "ES512") {
        md = EVP_sha512();
      } else {
        // default to SHA256
        md = EVP_sha256();
      }

      if (verifySignatureEC(jwk->ec_key_.get(), md, jwt.signature_, signed_data)) {
        // Verification succeeded.
        return Status::Ok;
      }
    } else if (jwk->kty_ == "RSA") {
      const EVP_MD* md;
      if (jwt.alg_ == "RS384" || jwt.alg_ == "PS384") {
        md = EVP_sha384();
      } else if (jwt.alg_ == "RS512" || jwt.alg_ == "PS512") {
        md = EVP_sha512();
      } else {
        // default to SHA256
        md = EVP_sha256();
      }

      if (jwt.alg_.compare(0, 2, "RS") == 0) {
        if (verifySignatureRSA(jwk->rsa_.get(), md, jwt.signature_, signed_data)) {
          // Verification succeeded.
          return Status::Ok;
        }
      } else if (jwt.alg_.compare(0, 2, "PS") == 0) {
        if (verifySignatureRSAPSS(jwk->rsa_.get(), md, jwt.signature_, signed_data)) {
          // Verification succeeded.
          return Status::Ok;
        }
      }
    } else if (jwk->kty_ == "oct") {
      const EVP_MD* md;
      if (jwt.alg_ == "HS384") {
        md = EVP_sha384();
      } else if (jwt.alg_ == "HS512") {
        md = EVP_sha512();
      } else {
        // default to SHA256
        md = EVP_sha256();
      }

      if (verifySignatureOct(jwk->hmac_key_, md, jwt.signature_, signed_data)) {
        // Verification succeeded.
        return Status::Ok;
      }
    } else if (jwk->kty_ == "OKP" && jwk->crv_ == "Ed25519") {
      Status status = verifySignatureEd25519(jwk->okp_key_raw_, jwt.signature_, signed_data);
      // For verification failures keep going and try the rest of the keys in
      // the JWKS. Otherwise status is either OK or an error with the JWT and we
      // can return immediately.
      if (status == Status::Ok || status == Status::JwtEd25519SignatureWrongLength) {
        return status;
      }
    }
#ifndef ENVOY_SSL_OPENSSL
    // OpenSSL builds parse no AKP keys.
    if (jwk->kty_ == "AKP") {
      Status status = verifySignatureAKP(*jwk, jwt.signature_, signed_data);
      // As for Ed25519, a wrong length is an error with the JWT itself.
      if (status == Status::Ok || status == Status::JwtMlDsaSignatureWrongLength) {
        return status;
      }
    }
#endif
  }

  // Verification failed.
  return kid_alg_matched ? Status::JwtVerificationFail : Status::JwksKidAlgMismatch;
}

Status verifyJwt(const Jwt& jwt, const Jwks& jwks) {
  return verifyJwt(jwt, jwks, absl::ToUnixSeconds(absl::Now()));
}

Status verifyJwt(const Jwt& jwt, const Jwks& jwks, uint64_t now, uint64_t clock_skew) {
  Status time_status = jwt.verifyTimeConstraint(now, clock_skew);
  if (time_status != Status::Ok) {
    return time_status;
  }

  return verifyJwtWithoutTimeChecking(jwt, jwks);
}

Status verifyJwt(const Jwt& jwt, const Jwks& jwks, const std::vector<std::string>& audiences) {
  return verifyJwt(jwt, jwks, audiences, absl::ToUnixSeconds(absl::Now()));
}

Status verifyJwt(const Jwt& jwt, const Jwks& jwks, const std::vector<std::string>& audiences,
                 uint64_t now) {
  CheckAudience checker(audiences);
  if (!checker.areAudiencesAllowed(jwt.audiences_)) {
    return Status::JwtAudienceNotAllowed;
  }
  return verifyJwt(jwt, jwks, now);
}

} // namespace JwtVerify
} // namespace Envoy
