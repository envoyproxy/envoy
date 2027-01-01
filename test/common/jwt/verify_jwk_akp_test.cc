// Copyright Envoy Project Authors
// SPDX-License-Identifier: Apache-2.0

#include "source/common/jwt/verify.h"

#include "test/common/jwt/ml_dsa_test_vectors.h"
#include "test/common/jwt/test_common.h"

#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace JwtVerify {
namespace {

// An RSA key and RS256 token, copied from verify_jwk_rsa_test.cc.
const std::string RsaKeyJwk = R"(
    {
      "kty": "RSA",
      "alg": "RS256",
      "use": "sig",
      "kid": "b3319a147514df7ee5e4bcdee51350cc890cc89e",
      "n": "qDi7Tx4DhNvPQsl1ofxxc2ePQFcs-L0mXYo6TGS64CY_2WmOtvYlcLNZjhuddZVV2X88m0MfwaSA16wE-RiKM9hqo5EY8BPXj57CMiYAyiHuQPp1yayjMgoE1P2jvp4eqF-BTillGJt5W5RuXti9uqfMtCQdagB8EC3MNRuU_KdeLgBy3lS3oo4LOYd-74kRBVZbk2wnmmb7IhP9OoLc1-7-9qU1uhpDxmE6JwBau0mDSwMnYDS4G_ML17dC-ZDtLd1i24STUw39KH0pcSdfFbL2NtEZdNeam1DDdk0iUtJSPZliUHJBI_pj8M-2Mn_oA8jBuI8YKwBqYkZCN1I95Q",
      "e": "AQAB"
    })";

// SPELLCHECKER(off)
// Header:
// {"alg":"RS256","typ":"JWT","kid":"b3319a147514df7ee5e4bcdee51350cc890cc89e"}
// Payload:
// {"iss":"https://example.com","sub":"test@example.com","exp":1501281058}
// SPELLCHECKER(on)
const std::string JwtRs256 =
    "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6ImIzMzE5YTE0NzUxNGRmN2VlNWU0"
    "YmNkZWU1MTM1MGNjODkwY2M4OWUifQ."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSIs"
    "ImV4cCI6MTUwMTI4MTA1OH0.QYWtQR2JNhLBJXtpJfFisF0WSyzLbD-9dynqwZt_"
    "KlQZAIoZpr65BRNEyRzpt0jYrk7RA7hUR2cS9kB3AIKuWA8kVZubrVhSv_fiX6phjf_"
    "bZYj92kDtMiPJf7RCuGyMgKXwwf4b1Sr67zamcTmQXf26DT415rnrUHVqTlOIW50TjNa1bbO"
    "fNyKZC3LFnKGEzkfaIeXYdGiSERVOTtOFF5cUtZA2OVyeAT3mE1NuBWxz0v7xJ4zdIwHwxFU"
    "wd_5tB57j_"
    "zCEC9NwnwTiZ8wcaSyMWc4GJUn4bJs22BTNlRt5ElWl6RuBohxZA7nXwWig5CoLZmCpYpb8L"
    "fBxyCpqJQ";

std::string jwksOf(const std::vector<std::string>& keys) {
  std::string out = R"({"keys": [)";
  for (size_t i = 0; i < keys.size(); ++i) {
    out += (i == 0 ? "" : ",") + keys[i];
  }
  return out + "]}";
}

const std::string AkpJwks = jwksOf({akpJwk("ML-DSA-44", "mldsa44", MlDsa44PublicKey),
                                    akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey),
                                    akpJwk("ML-DSA-87", "mldsa87", MlDsa87PublicKey)});

#ifndef ENVOY_SSL_OPENSSL

// Like fuzzJwtSignatureBits, but only flips the bits of every SampleStride-th byte and of the last
// byte: flipping every bit of an ML-DSA signature is tens of thousands of verifications, too slow
// under sanitizers and coverage.
constexpr size_t SampleStride = 61;

void fuzzMlDsaSignatureBits(const Jwt& jwt, std::function<void(const Jwt& jwt)> test_fn) {
  const size_t size = jwt.signature_.size();
  std::vector<size_t> bytes;
  for (size_t b = 0; b < size; b += SampleStride) {
    bytes.push_back(b);
  }
  if (bytes.back() != size - 1) {
    bytes.push_back(size - 1);
  }
  for (const size_t b : bytes) {
    for (int bit = 0; bit < 8; ++bit) {
      Jwt fuzz_jwt(jwt);
      fuzz_jwt.signature_[b] ^= static_cast<char>(1 << bit);
      test_fn(fuzz_jwt);
    }
  }
}

class VerifyJwkAKPTest : public testing::Test {
protected:
  void SetUp() override {
    jwks_ = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
    ASSERT_EQ(jwks_->getStatus(), Status::Ok);
    ASSERT_EQ(jwks_->keys().size(), 3);
  }

  JwksPtr jwks_;
};

TEST_F(VerifyJwkAKPTest, MlDsa65KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(jwt.alg_, "ML-DSA-65");
  EXPECT_EQ(jwt.signature_.size(), 3309);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzMlDsaSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
  fuzzJwtSignatureLength(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtMlDsaSignatureWrongLength);
  });
}

TEST_F(VerifyJwkAKPTest, MlDsa44KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa44), Status::Ok);
  EXPECT_EQ(jwt.signature_.size(), 2420);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzMlDsaSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
}

TEST_F(VerifyJwkAKPTest, MlDsa87KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa87), Status::Ok);
  EXPECT_EQ(jwt.signature_.size(), 4627);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzMlDsaSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
}

TEST_F(VerifyJwkAKPTest, NoKidOK) {
  // Without a kid, only the key whose alg matches is tried.
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65NoKid), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);
}

TEST_F(VerifyJwkAKPTest, NonExistKidFail) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65NonExistKid), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, SignedByOtherKeyFail) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65WrongKey), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwtVerificationFail);
}

TEST_F(VerifyJwkAKPTest, TamperedPayloadFail) {
  // Swap the payload for another one, keeping the ML-DSA-65 signature.
  std::vector<std::string> parts = absl::StrSplit(JwtMlDsa65, '.');
  ASSERT_EQ(parts.size(), 3);
  parts[1] = "eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoiYWRtaW5AZXhhbXBsZS5jb20ifQ";
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(absl::StrJoin(parts, ".")), Status::Ok);
  EXPECT_EQ(jwt.sub_, "admin@example.com");
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwtVerificationFail);
}

TEST_F(VerifyJwkAKPTest, KeyOnlyVerifiesItsOwnAlg) {
  // Signed by the ML-DSA-44 key, but the header says ML-DSA-65.
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa44KeyClaims65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, PubkeyNoKidOK) {
  jwks_ = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);
}

TEST_F(VerifyJwkAKPTest, RsaTokenRefusedByAkpKey) {
  // An AKP key with the RSA key's kid does not verify an RS256 token.
  jwks_ = Jwks::createFrom(
      jwksOf({akpJwk("ML-DSA-65", "b3319a147514df7ee5e4bcdee51350cc890cc89e", MlDsa65PublicKey)}),
      Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MlDsaTokenRefusedByRsaKey) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65RsaKid), Status::Ok);

  jwks_ = Jwks::createFrom(jwksOf({RsaKeyJwk}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);

  // Also when the RSA key has no alg, which would otherwise let it try any alg.
  std::string rsa_no_alg = RsaKeyJwk;
  const std::string alg_claim = R"("alg": "RS256",)";
  rsa_no_alg.erase(rsa_no_alg.find(alg_claim), alg_claim.length());
  jwks_ = Jwks::createFrom(jwksOf({rsa_no_alg}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MlDsaTokenRefusedByOkpKey) {
  // An Ed25519 key without alg does not verify ML-DSA either.
  jwks_ = Jwks::createFrom(
      R"({"keys": [{"kty": "OKP", "crv": "Ed25519", "kid": "mldsa65",
                    "x": "6hH43mEbo-h7iigPm9zLKHH5oEc-bjIXD_t4PLPqHLQ"}]})",
      Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MixedJwksOK) {
  // RSA beside AKP keys: both RS256 and ML-DSA tokens verify, each with its own key.
  jwks_ = Jwks::createFrom(jwksOf({RsaKeyJwk, akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey),
                                   akpJwk("ML-DSA-44", "mldsa44", MlDsa44PublicKey)}),
                           Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  ASSERT_EQ(jwks_->keys().size(), 3);

  Jwt rsa_jwt;
  ASSERT_EQ(rsa_jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_jwt, *jwks_, 1), Status::Ok);

  Jwt mldsa_jwt;
  ASSERT_EQ(mldsa_jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(mldsa_jwt, *jwks_), Status::Ok);

  Jwt no_kid_jwt;
  ASSERT_EQ(no_kid_jwt.parseFromString(JwtMlDsa65NoKid), Status::Ok);
  EXPECT_EQ(verifyJwt(no_kid_jwt, *jwks_), Status::Ok);

  // An ML-DSA token whose kid names the RSA key finds no key to verify it.
  Jwt rsa_kid_jwt;
  ASSERT_EQ(rsa_kid_jwt.parseFromString(JwtMlDsa65RsaKid), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_kid_jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST(JwksParseAKPTest, GoodAKP) {
  auto jwks = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
  ASSERT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 3);
  EXPECT_EQ(jwks->keys()[0]->kty_, "AKP");
  EXPECT_EQ(jwks->keys()[0]->alg_, "ML-DSA-44");
  ASSERT_TRUE(
      absl::holds_alternative<std::unique_ptr<MLDSA44_public_key>>(jwks->keys()[0]->mldsa_key_));
  EXPECT_NE(absl::get<std::unique_ptr<MLDSA44_public_key>>(jwks->keys()[0]->mldsa_key_), nullptr);
  EXPECT_EQ(jwks->keys()[1]->alg_, "ML-DSA-65");
  ASSERT_TRUE(
      absl::holds_alternative<std::unique_ptr<MLDSA65_public_key>>(jwks->keys()[1]->mldsa_key_));
  EXPECT_NE(absl::get<std::unique_ptr<MLDSA65_public_key>>(jwks->keys()[1]->mldsa_key_), nullptr);
  EXPECT_EQ(jwks->keys()[2]->alg_, "ML-DSA-87");
  ASSERT_TRUE(
      absl::holds_alternative<std::unique_ptr<MLDSA87_public_key>>(jwks->keys()[2]->mldsa_key_));
  EXPECT_NE(absl::get<std::unique_ptr<MLDSA87_public_key>>(jwks->keys()[2]->mldsa_key_), nullptr);
}

TEST(JwksParseAKPTest, AlgDoesNotMatchKeySize) {
  // An ML-DSA-65 public key published as ML-DSA-44, and the other way round.
  auto jwks =
      Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "a", MlDsa44PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-87", "a", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
}

TEST(JwksParseAKPTest, BadAKPKeyIgnoredBesideGoodOne) {
  // A bad AKP key does not stop the other keys from loading.
  auto jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa65PublicKey), RsaKeyJwk}),
                               Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 1);
  EXPECT_EQ(jwks->keys()[0]->kty_, "RSA");
}

TEST(JwksParseAKPTest, PrivRefused) {
  // A valid public key that also carries "priv" is refused (RFC 9964 section 3), and the other
  // keys in the JWKS still load.
  std::string with_priv = akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey);
  const std::string seed = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
  with_priv.insert(with_priv.size() - 1, R"(, "priv": ")" + seed + R"(")");
  auto jwks = Jwks::createFrom(jwksOf({with_priv}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPKeyHasPriv);

  jwks = Jwks::createFrom(jwksOf({with_priv, RsaKeyJwk}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 1);
  EXPECT_EQ(jwks->keys()[0]->kty_, "RSA");
}

TEST(JwksParseAKPTest, PaddedPubRefused) {
  // RFC 7515 section 2: base64url without padding. ML-DSA-44 (1312 bytes) and ML-DSA-65 (1952
  // bytes) public keys would need padding; ML-DSA-87 (2592 bytes) never does.
  auto jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa44PublicKey + "==")}),
                               Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubBadBase64);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "a", MlDsa65PublicKey + "=")}),
                          Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubBadBase64);
}

#else // ENVOY_SSL_OPENSSL

// The OpenSSL compatibility layer has no ML-DSA: AKP keys are refused with a clear status, the
// ML-DSA algorithms are not implemented, and the other keys in a JWKS still load.
TEST(VerifyJwkAKPOpenSslTest, NotSupported) {
  auto akp = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
  EXPECT_EQ(akp->getStatus(), Status::JwksAKPKeyNotSupported);

  auto mixed = Jwks::createFrom(
      jwksOf({RsaKeyJwk, akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(mixed->getStatus(), Status::Ok);
  ASSERT_EQ(mixed->keys().size(), 1);

  Jwt rsa_jwt;
  ASSERT_EQ(rsa_jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_jwt, *mixed, 1), Status::Ok);

  Jwt mldsa_jwt;
  EXPECT_EQ(mldsa_jwt.parseFromString(JwtMlDsa65), Status::JwtHeaderNotImplementedAlg);
}

#endif // ENVOY_SSL_OPENSSL

} // namespace
} // namespace JwtVerify
} // namespace Envoy
