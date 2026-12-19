#pragma once

// Copyright 2018 Google LLC
// Copyright Envoy Project Authors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "source/common/jwt/status.h"

#include "absl/strings/string_view.h"
#include "absl/types/variant.h"
#include "openssl/ec.h"
#include "openssl/evp.h"
#include "openssl/pem.h"

#ifndef ENVOY_SSL_OPENSSL
#include "openssl/mldsa.h"
#endif

namespace Envoy {
namespace JwtVerify {

// The ML-DSA "alg" values, defined for JOSE by RFC 9964. Each is verified only with an "AKP" key.
inline constexpr absl::string_view MlDsa44Alg = "ML-DSA-44";
inline constexpr absl::string_view MlDsa65Alg = "ML-DSA-65";
inline constexpr absl::string_view MlDsa87Alg = "ML-DSA-87";

inline bool isMlDsaAlg(absl::string_view alg) {
  return alg == MlDsa44Alg || alg == MlDsa65Alg || alg == MlDsa87Alg;
}

#ifndef ENVOY_SSL_OPENSSL
// The parsed public key of an "AKP" key. Its type is the ML-DSA parameter set of the key's alg.
using MlDsaPublicKey =
    absl::variant<std::unique_ptr<MLDSA44_public_key>, std::unique_ptr<MLDSA65_public_key>,
                  std::unique_ptr<MLDSA87_public_key>>;
#endif

/**
 *  Class to parse and a hold JSON Web Key Set.
 *
 *  Usage example:
 *    JwksPtr keys = Jwks::createFrom(jwks_string, type);
 *    if (keys->getStatus() == Status::Ok) { ... }
 */
class Jwks : public WithStatus {
public:
  // Format of public key.
  enum Type { JWKS, PEM };

  // Create from string
  static std::unique_ptr<Jwks> createFrom(const std::string& pkey, Type type);
  // Executes to createFrom with type=PEM and sets additional JWKS parameters
  // not specified within the PEM.
  static std::unique_ptr<Jwks> createFromPem(const std::string& pkey, const std::string& kid,
                                             const std::string& alg);

  // Adds a key to this keyset.
  Status addKeyFromPem(const std::string& pkey, const std::string& kid, const std::string& alg);

  // Struct for JSON Web Key
  struct Pubkey {
    std::string hmac_key_;
    std::string kid_;
    std::string x5t_s256_;
    std::string x5t_;
    std::string kty_;
    std::string alg_;
    std::string crv_;
    bssl::UniquePtr<RSA> rsa_;
    bssl::UniquePtr<EC_KEY> ec_key_;
    std::string okp_key_raw_;
#ifndef ENVOY_SSL_OPENSSL
    MlDsaPublicKey mldsa_key_;
#endif
    bssl::UniquePtr<BIO> bio_;
    bssl::UniquePtr<X509> x509_;
  };
  using PubkeyPtr = std::unique_ptr<Pubkey>;

  // Access to list of Jwks
  const std::vector<PubkeyPtr>& keys() const { return keys_; }

private:
  // Create Jwks
  void createFromJwksCore(const std::string& pkey_jwks);
  // Create PEM
  void createFromPemCore(const std::string& pkey_pem);

  // List of Jwks
  std::vector<PubkeyPtr> keys_;
};

using JwksPtr = std::unique_ptr<Jwks>;

} // namespace JwtVerify
} // namespace Envoy
