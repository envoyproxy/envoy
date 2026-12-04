#include "source/common/crypto/utility_impl.h"

#include <limits>
#include <optional>

#include "source/common/common/assert.h"
#include "source/common/crypto/crypto_impl.h"

#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "openssl/cipher.h"
#include "openssl/err.h"
#include "openssl/mem.h"
#include "openssl/pem.h"
#include "openssl/rand.h"
#include "openssl/rsa.h"

namespace Envoy {
namespace Common {
namespace Crypto {

std::vector<uint8_t> UtilityImpl::getSha256Digest(const Buffer::Instance& buffer) {
  std::vector<uint8_t> digest(SHA256_DIGEST_LENGTH);
  bssl::ScopedEVP_MD_CTX ctx;
  auto rc = EVP_DigestInit(ctx.get(), EVP_sha256());
  RELEASE_ASSERT(rc == 1, "Failed to init digest context");
  for (const auto& slice : buffer.getRawSlices()) {
    rc = EVP_DigestUpdate(ctx.get(), slice.mem_, slice.len_);
    RELEASE_ASSERT(rc == 1, "Failed to update digest");
  }
  rc = EVP_DigestFinal(ctx.get(), digest.data(), nullptr);
  RELEASE_ASSERT(rc == 1, "Failed to finalize digest");
  return digest;
}

std::vector<uint8_t> UtilityImpl::getSha256Digest(absl::string_view text) {
  std::vector<uint8_t> digest(SHA256_DIGEST_LENGTH);
  const auto rc =
      EVP_Digest(text.data(), text.size(), digest.data(), nullptr, EVP_sha256(), nullptr);
  RELEASE_ASSERT(rc == 1, "Failed to compute digest");
  return digest;
}

std::vector<uint8_t> UtilityImpl::getSha256Hmac(absl::Span<const uint8_t> key,
                                                absl::string_view message) {
  std::vector<uint8_t> hmac(SHA256_DIGEST_LENGTH);
  const auto ret =
      HMAC(EVP_sha256(), key.data(), key.size(), reinterpret_cast<const uint8_t*>(message.data()),
           message.size(), hmac.data(), nullptr);
  RELEASE_ASSERT(ret != nullptr, "Failed to create HMAC");
  return hmac;
}

absl::Status UtilityImpl::verifySignature(absl::string_view hash_function, PKeyObject& key,
                                          absl::Span<const uint8_t> signature,
                                          absl::Span<const uint8_t> text) {
  bssl::ScopedEVP_MD_CTX ctx;

  const EVP_MD* md = getHashFunction(hash_function);

  if (md == nullptr) {
    return absl::InvalidArgumentError(absl::StrCat(hash_function, " is not supported."));
  }
  EVP_PKEY* pkey = key.getEVP_PKEY();

  if (pkey == nullptr) {
    return absl::InternalError("Failed to initialize digest verify.");
  }

  int ok = EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, pkey);
  if (!ok) {
    return absl::InternalError("Failed to initialize digest verify.");
  }

  ok = EVP_DigestVerify(ctx.get(), signature.data(), signature.size(), text.data(), text.size());

  if (ok == 1) {
    return absl::OkStatus();
  }

  return absl::InternalError(absl::StrCat("Failed to verify digest. Error code: ", ok));
}

absl::StatusOr<std::vector<uint8_t>> UtilityImpl::sign(absl::string_view hash_function,
                                                       PKeyObject& key,
                                                       absl::Span<const uint8_t> text) {
  bssl::ScopedEVP_MD_CTX ctx;

  const EVP_MD* md = getHashFunction(hash_function);

  if (md == nullptr) {
    return absl::InvalidArgumentError(absl::StrCat(hash_function, " is not supported."));
  }

  EVP_PKEY* pkey = key.getEVP_PKEY();

  if (pkey == nullptr) {
    return absl::InternalError("Invalid key type: private key required for signing operation.");
  }

  int ok = EVP_DigestSignInit(ctx.get(), nullptr, md, nullptr, pkey);
  if (!ok) {
    return absl::InternalError("Invalid private key: key data is corrupted or malformed.");
  }

  size_t sig_len = 0;
  ok = EVP_DigestSign(ctx.get(), nullptr, &sig_len, text.data(), text.size());
  if (!ok) {
    return absl::InternalError("Failed to get signature length.");
  }

  std::vector<uint8_t> signature(sig_len);
  ok = EVP_DigestSign(ctx.get(), signature.data(), &sig_len, text.data(), text.size());
  if (!ok) {
    return absl::InternalError("Failed to create signature.");
  }

  RELEASE_ASSERT(signature.size() >= sig_len, "signature.size() >= sig_len");
  signature.resize(sig_len);
  return signature;
}

namespace {
// Template helper for importing keys with different formats and types
template <typename KeyObjectType, typename ParseFunction>
PKeyObjectPtr importKeyPEM(absl::string_view key, ParseFunction parse_func) {
  // PEM format: Use PEM parsing which automatically handles both PKCS#1 and PKCS#8 formats
  bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(key.data(), key.size()));
  if (!bio) {
    return std::make_unique<KeyObjectType>(nullptr);
  }
  return std::make_unique<KeyObjectType>(parse_func(bio.get(), nullptr, nullptr, nullptr));
}

template <typename KeyObjectType, typename ParseFunction>
PKeyObjectPtr importKeyDER(absl::Span<const uint8_t> key, ParseFunction parse_func) {
  // DER format: Use DER parsing
  CBS cbs({key.data(), key.size()});
  return std::make_unique<KeyObjectType>(parse_func(&cbs));
}

// Clears the SSL error queue so that failures don't leak into unrelated SSL operations on the
// same thread, and returns an internal error with the given message.
absl::Status sslError(absl::string_view message) {
  ERR_clear_error();
  return absl::InternalError(message);
}

absl::Status unsupportedAlgorithm(absl::string_view algorithm) {
  return absl::InvalidArgumentError(absl::StrCat(algorithm, " is not supported."));
}

// RSA key encryption algorithms (RFC 7518 section 4.2 and 4.3).
struct RsaAlgorithm {
  int padding;
  // OAEP and MGF1 digest. nullptr for PKCS#1 v1.5.
  const EVP_MD* md;
};

std::optional<RsaAlgorithm> getRsaAlgorithm(absl::string_view name) {
  if (name == "RSA1_5") {
    return RsaAlgorithm{RSA_PKCS1_PADDING, nullptr};
  } else if (name == "RSA-OAEP") {
    return RsaAlgorithm{RSA_PKCS1_OAEP_PADDING, EVP_sha1()};
  } else if (name == "RSA-OAEP-256") {
    return RsaAlgorithm{RSA_PKCS1_OAEP_PADDING, EVP_sha256()};
  } else if (name == "RSA-OAEP-384") {
    return RsaAlgorithm{RSA_PKCS1_OAEP_PADDING, EVP_sha384()};
  } else if (name == "RSA-OAEP-512") {
    return RsaAlgorithm{RSA_PKCS1_OAEP_PADDING, EVP_sha512()};
  }
  return std::nullopt;
}

absl::StatusOr<std::vector<uint8_t>> rsaCrypt(bool encrypt, absl::string_view algorithm,
                                              PKeyObject& key, absl::Span<const uint8_t> input) {
  const auto alg = getRsaAlgorithm(algorithm);
  if (!alg.has_value()) {
    return unsupportedAlgorithm(algorithm);
  }

  EVP_PKEY* pkey = key.getEVP_PKEY();
  if (pkey == nullptr || EVP_PKEY_id(pkey) != EVP_PKEY_RSA) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid key: ", algorithm, " requires an RSA key."));
  }

  // The context setup only fails on allocation failure or invalid parameters, and the parameters
  // are fixed by the algorithm.
  bssl::UniquePtr<EVP_PKEY_CTX> ctx(EVP_PKEY_CTX_new(pkey, nullptr));
  RELEASE_ASSERT(ctx != nullptr, "Failed to create key context");
  int rc = encrypt ? EVP_PKEY_encrypt_init(ctx.get()) : EVP_PKEY_decrypt_init(ctx.get());
  RELEASE_ASSERT(rc == 1, "Failed to initialize RSA context");
  rc = EVP_PKEY_CTX_set_rsa_padding(ctx.get(), alg->padding);
  RELEASE_ASSERT(rc == 1, "Failed to set RSA padding");
  if (alg->md != nullptr) {
    rc = EVP_PKEY_CTX_set_rsa_oaep_md(ctx.get(), alg->md);
    RELEASE_ASSERT(rc == 1, "Failed to set OAEP digest");
    rc = EVP_PKEY_CTX_set_rsa_mgf1_md(ctx.get(), alg->md);
    RELEASE_ASSERT(rc == 1, "Failed to set MGF1 digest");
  }

  // The output is at most the size of the modulus.
  auto* const operation = encrypt ? EVP_PKEY_encrypt : EVP_PKEY_decrypt;
  std::vector<uint8_t> out(EVP_PKEY_size(pkey));
  size_t out_len = out.size();
  if (operation(ctx.get(), out.data(), &out_len, input.data(), input.size()) != 1) {
    return sslError(encrypt ? "Failed to encrypt." : "Failed to decrypt.");
  }
  out.resize(out_len);
  return out;
}

// Symmetric algorithms (RFC 7518 sections 4.7, 5.2 and 5.3).
enum class SymmetricMode { Gcm, CbcHmac };

struct SymmetricAlgorithm {
  SymmetricMode mode;
  // Total key length in bytes. For CbcHmac this is the MAC key plus the encryption key.
  size_t key_length;
  const EVP_CIPHER* cipher;
  // HMAC digest for CbcHmac, nullptr otherwise.
  const EVP_MD* md;
};

std::optional<SymmetricAlgorithm> getSymmetricAlgorithm(absl::string_view name) {
  if (name == "A128GCM" || name == "A128GCMKW") {
    return SymmetricAlgorithm{SymmetricMode::Gcm, 16, EVP_aes_128_gcm(), nullptr};
  } else if (name == "A192GCM" || name == "A192GCMKW") {
    return SymmetricAlgorithm{SymmetricMode::Gcm, 24, EVP_aes_192_gcm(), nullptr};
  } else if (name == "A256GCM" || name == "A256GCMKW") {
    return SymmetricAlgorithm{SymmetricMode::Gcm, 32, EVP_aes_256_gcm(), nullptr};
  } else if (name == "A128CBC-HS256") {
    return SymmetricAlgorithm{SymmetricMode::CbcHmac, 32, EVP_aes_128_cbc(), EVP_sha256()};
  } else if (name == "A192CBC-HS384") {
    return SymmetricAlgorithm{SymmetricMode::CbcHmac, 48, EVP_aes_192_cbc(), EVP_sha384()};
  } else if (name == "A256CBC-HS512") {
    return SymmetricAlgorithm{SymmetricMode::CbcHmac, 64, EVP_aes_256_cbc(), EVP_sha512()};
  }
  return std::nullopt;
}

constexpr size_t kGcmIvLength = 12;
constexpr size_t kGcmTagLength = 16;
constexpr size_t kCbcIvLength = 16;

// The EVP_CIPHER interface takes int lengths.
bool fitsInt(absl::Span<const uint8_t> data) {
  return data.size() <= static_cast<size_t>(std::numeric_limits<int>::max() - 32);
}

// Returns the caller's IV, or a random one when empty.
absl::StatusOr<std::vector<uint8_t>> getOrGenerateIv(absl::Span<const uint8_t> iv, size_t length) {
  if (iv.empty()) {
    std::vector<uint8_t> generated(length);
    RELEASE_ASSERT(RAND_bytes(generated.data(), generated.size()) == 1,
                   "Failed to generate random IV");
    return generated;
  }
  if (iv.size() != length) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid IV length: expected ", length, " bytes, got ", iv.size(), "."));
  }
  return std::vector<uint8_t>(iv.begin(), iv.end());
}

absl::Status checkIvLength(absl::Span<const uint8_t> iv, size_t length) {
  if (iv.size() != length) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid IV length: expected ", length, " bytes, got ", iv.size(), "."));
  }
  return absl::OkStatus();
}

absl::Status checkTagLength(absl::Span<const uint8_t> tag, size_t length) {
  if (tag.size() != length) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid tag length: expected ", length, " bytes, got ", tag.size(), "."));
  }
  return absl::OkStatus();
}

absl::StatusOr<SymmetricEncryptionResult> aesGcmEncrypt(const EVP_CIPHER* cipher,
                                                        absl::Span<const uint8_t> key,
                                                        absl::Span<const uint8_t> plaintext,
                                                        absl::Span<const uint8_t> iv,
                                                        absl::Span<const uint8_t> aad) {
  SymmetricEncryptionResult result;
  auto iv_or = getOrGenerateIv(iv, kGcmIvLength);
  if (!iv_or.ok()) {
    return iv_or.status();
  }
  result.iv = std::move(*iv_or);

  // With the key and IV lengths checked and the input lengths fitting in an int, AES-GCM encryption
  // only fails on allocation failure.
  bssl::UniquePtr<EVP_CIPHER_CTX> ctx(EVP_CIPHER_CTX_new());
  RELEASE_ASSERT(ctx != nullptr, "Failed to create cipher context");
  int rc = EVP_EncryptInit_ex(ctx.get(), cipher, nullptr, key.data(), result.iv.data());
  RELEASE_ASSERT(rc == 1, "Failed to initialize cipher");

  int len = 0;
  // A null output buffer passes the input as additional authenticated data.
  if (!aad.empty()) {
    rc = EVP_EncryptUpdate(ctx.get(), nullptr, &len, aad.data(), static_cast<int>(aad.size()));
    RELEASE_ASSERT(rc == 1, "Failed to process additional authenticated data");
  }
  result.ciphertext.resize(plaintext.size());
  int out_len = 0;
  if (!plaintext.empty()) {
    rc = EVP_EncryptUpdate(ctx.get(), result.ciphertext.data(), &len, plaintext.data(),
                           static_cast<int>(plaintext.size()));
    RELEASE_ASSERT(rc == 1, "Failed to encrypt");
    out_len = len;
  }
  rc = EVP_EncryptFinal_ex(ctx.get(), result.ciphertext.data() + out_len, &len);
  RELEASE_ASSERT(rc == 1, "Failed to finalize encryption");
  result.ciphertext.resize(out_len + len);

  result.tag.resize(kGcmTagLength);
  rc = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kGcmTagLength, result.tag.data());
  RELEASE_ASSERT(rc == 1, "Failed to get the authentication tag");
  return result;
}

absl::StatusOr<std::vector<uint8_t>>
aesGcmDecrypt(const EVP_CIPHER* cipher, absl::Span<const uint8_t> key,
              absl::Span<const uint8_t> ciphertext, absl::Span<const uint8_t> iv,
              absl::Span<const uint8_t> aad, absl::Span<const uint8_t> tag) {
  if (auto status = checkIvLength(iv, kGcmIvLength); !status.ok()) {
    return status;
  }
  if (auto status = checkTagLength(tag, kGcmTagLength); !status.ok()) {
    return status;
  }

  // Only the final authentication check depends on the input. The other calls only fail on
  // allocation failure.
  bssl::UniquePtr<EVP_CIPHER_CTX> ctx(EVP_CIPHER_CTX_new());
  RELEASE_ASSERT(ctx != nullptr, "Failed to create cipher context");
  int rc = EVP_DecryptInit_ex(ctx.get(), cipher, nullptr, key.data(), iv.data());
  RELEASE_ASSERT(rc == 1, "Failed to initialize cipher");

  int len = 0;
  if (!aad.empty()) {
    rc = EVP_DecryptUpdate(ctx.get(), nullptr, &len, aad.data(), static_cast<int>(aad.size()));
    RELEASE_ASSERT(rc == 1, "Failed to process additional authenticated data");
  }
  std::vector<uint8_t> plaintext(ciphertext.size());
  int out_len = 0;
  if (!ciphertext.empty()) {
    rc = EVP_DecryptUpdate(ctx.get(), plaintext.data(), &len, ciphertext.data(),
                           static_cast<int>(ciphertext.size()));
    RELEASE_ASSERT(rc == 1, "Failed to decrypt");
    out_len = len;
  }
  rc = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, kGcmTagLength,
                           const_cast<uint8_t*>(tag.data()));
  RELEASE_ASSERT(rc == 1, "Failed to set the authentication tag");
  if (EVP_DecryptFinal_ex(ctx.get(), plaintext.data() + out_len, &len) != 1) {
    return sslError("Failed to decrypt: authentication failed.");
  }
  plaintext.resize(out_len + len);
  return plaintext;
}

// Computes the AES-CBC-HMAC-SHA2 authentication tag (RFC 7518 section 5.2.2.1):
// the first T_LEN bytes of HMAC(MAC_KEY, A || IV || E || AL), where T_LEN is the MAC key length.
std::vector<uint8_t> cbcHmacTag(const EVP_MD* md, absl::Span<const uint8_t> mac_key,
                                absl::Span<const uint8_t> aad, absl::Span<const uint8_t> iv,
                                absl::Span<const uint8_t> ciphertext) {
  std::vector<uint8_t> input;
  input.reserve(aad.size() + iv.size() + ciphertext.size() + 8);
  input.insert(input.end(), aad.begin(), aad.end());
  input.insert(input.end(), iv.begin(), iv.end());
  input.insert(input.end(), ciphertext.begin(), ciphertext.end());
  // AL: the number of bits in the AAD as a 64-bit big-endian integer.
  const uint64_t aad_bits = static_cast<uint64_t>(aad.size()) * 8;
  for (int shift = 56; shift >= 0; shift -= 8) {
    input.push_back(static_cast<uint8_t>(aad_bits >> shift));
  }

  std::vector<uint8_t> mac(EVP_MAX_MD_SIZE);
  unsigned int mac_len = 0;
  const auto* ret =
      HMAC(md, mac_key.data(), mac_key.size(), input.data(), input.size(), mac.data(), &mac_len);
  RELEASE_ASSERT(ret != nullptr, "Failed to create HMAC");
  RELEASE_ASSERT(mac_len >= mac_key.size(), "HMAC output shorter than the tag");
  mac.resize(mac_key.size());
  return mac;
}

absl::StatusOr<SymmetricEncryptionResult> aesCbcHmacEncrypt(const SymmetricAlgorithm& alg,
                                                            absl::Span<const uint8_t> key,
                                                            absl::Span<const uint8_t> plaintext,
                                                            absl::Span<const uint8_t> iv,
                                                            absl::Span<const uint8_t> aad) {
  const size_t half = alg.key_length / 2;
  const auto mac_key = key.first(half);
  const auto enc_key = key.subspan(half);

  SymmetricEncryptionResult result;
  auto iv_or = getOrGenerateIv(iv, kCbcIvLength);
  if (!iv_or.ok()) {
    return iv_or.status();
  }
  result.iv = std::move(*iv_or);

  // With the key and IV lengths checked and the input length fitting in an int, AES-CBC encryption
  // with padding only fails on allocation failure.
  bssl::UniquePtr<EVP_CIPHER_CTX> ctx(EVP_CIPHER_CTX_new());
  RELEASE_ASSERT(ctx != nullptr, "Failed to create cipher context");
  int rc = EVP_EncryptInit_ex(ctx.get(), alg.cipher, nullptr, enc_key.data(), result.iv.data());
  RELEASE_ASSERT(rc == 1, "Failed to initialize cipher");

  // PKCS#7 padding adds up to one block.
  result.ciphertext.resize(plaintext.size() + kCbcIvLength);
  int len = 0;
  int out_len = 0;
  if (!plaintext.empty()) {
    rc = EVP_EncryptUpdate(ctx.get(), result.ciphertext.data(), &len, plaintext.data(),
                           static_cast<int>(plaintext.size()));
    RELEASE_ASSERT(rc == 1, "Failed to encrypt");
    out_len = len;
  }
  rc = EVP_EncryptFinal_ex(ctx.get(), result.ciphertext.data() + out_len, &len);
  RELEASE_ASSERT(rc == 1, "Failed to finalize encryption");
  result.ciphertext.resize(out_len + len);

  result.tag = cbcHmacTag(alg.md, mac_key, aad, result.iv, result.ciphertext);
  return result;
}

absl::StatusOr<std::vector<uint8_t>>
aesCbcHmacDecrypt(const SymmetricAlgorithm& alg, absl::Span<const uint8_t> key,
                  absl::Span<const uint8_t> ciphertext, absl::Span<const uint8_t> iv,
                  absl::Span<const uint8_t> aad, absl::Span<const uint8_t> tag) {
  const size_t half = alg.key_length / 2;
  const auto mac_key = key.first(half);
  const auto enc_key = key.subspan(half);

  if (auto status = checkIvLength(iv, kCbcIvLength); !status.ok()) {
    return status;
  }
  if (auto status = checkTagLength(tag, half); !status.ok()) {
    return status;
  }

  // Authenticate before decrypting.
  const auto expected_tag = cbcHmacTag(alg.md, mac_key, aad, iv, ciphertext);
  if (CRYPTO_memcmp(expected_tag.data(), tag.data(), tag.size()) != 0) {
    return absl::InvalidArgumentError("Failed to decrypt: authentication failed.");
  }

  // Only the final padding check depends on the input. The other calls only fail on allocation
  // failure.
  bssl::UniquePtr<EVP_CIPHER_CTX> ctx(EVP_CIPHER_CTX_new());
  RELEASE_ASSERT(ctx != nullptr, "Failed to create cipher context");
  int rc = EVP_DecryptInit_ex(ctx.get(), alg.cipher, nullptr, enc_key.data(), iv.data());
  RELEASE_ASSERT(rc == 1, "Failed to initialize cipher");

  std::vector<uint8_t> plaintext(ciphertext.size() + kCbcIvLength);
  int len = 0;
  int out_len = 0;
  if (!ciphertext.empty()) {
    rc = EVP_DecryptUpdate(ctx.get(), plaintext.data(), &len, ciphertext.data(),
                           static_cast<int>(ciphertext.size()));
    RELEASE_ASSERT(rc == 1, "Failed to decrypt");
    out_len = len;
  }
  if (EVP_DecryptFinal_ex(ctx.get(), plaintext.data() + out_len, &len) != 1) {
    return sslError("Failed to decrypt.");
  }
  plaintext.resize(out_len + len);
  return plaintext;
}

absl::StatusOr<SymmetricAlgorithm> getSymmetricAlgorithmForKey(absl::string_view algorithm,
                                                               absl::Span<const uint8_t> key) {
  const auto alg = getSymmetricAlgorithm(algorithm);
  if (!alg.has_value()) {
    return unsupportedAlgorithm(algorithm);
  }
  if (key.size() != alg->key_length) {
    return absl::InvalidArgumentError(absl::StrCat("Invalid key length for ", algorithm,
                                                   ": expected ", alg->key_length, " bytes, got ",
                                                   key.size(), "."));
  }
  return *alg;
}

} // namespace

absl::StatusOr<std::vector<uint8_t>>
UtilityImpl::encryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                               absl::Span<const uint8_t> plaintext) {
  return rsaCrypt(true, algorithm, key, plaintext);
}

absl::StatusOr<std::vector<uint8_t>>
UtilityImpl::decryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                               absl::Span<const uint8_t> ciphertext) {
  return rsaCrypt(false, algorithm, key, ciphertext);
}

absl::StatusOr<SymmetricEncryptionResult>
UtilityImpl::encryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                              absl::Span<const uint8_t> plaintext, absl::Span<const uint8_t> iv,
                              absl::Span<const uint8_t> aad) {
  const auto alg = getSymmetricAlgorithmForKey(algorithm, key);
  if (!alg.ok()) {
    return alg.status();
  }
  if (!fitsInt(plaintext) || !fitsInt(aad)) {
    return absl::InvalidArgumentError("Input is too large.");
  }

  if (alg->mode == SymmetricMode::Gcm) {
    return aesGcmEncrypt(alg->cipher, key, plaintext, iv, aad);
  }
  return aesCbcHmacEncrypt(*alg, key, plaintext, iv, aad);
}

absl::StatusOr<std::vector<uint8_t>>
UtilityImpl::decryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                              absl::Span<const uint8_t> ciphertext, absl::Span<const uint8_t> iv,
                              absl::Span<const uint8_t> aad, absl::Span<const uint8_t> tag) {
  const auto alg = getSymmetricAlgorithmForKey(algorithm, key);
  if (!alg.ok()) {
    return alg.status();
  }
  if (!fitsInt(ciphertext) || !fitsInt(aad)) {
    return absl::InvalidArgumentError("Input is too large.");
  }

  if (alg->mode == SymmetricMode::Gcm) {
    return aesGcmDecrypt(alg->cipher, key, ciphertext, iv, aad, tag);
  }
  return aesCbcHmacDecrypt(*alg, key, ciphertext, iv, aad, tag);
}

PKeyObjectPtr UtilityImpl::importPublicKeyPEM(absl::string_view key) {
  return importKeyPEM<PKeyObject>(key, PEM_read_bio_PUBKEY);
}

PKeyObjectPtr UtilityImpl::importPublicKeyDER(absl::Span<const uint8_t> key) {
  return importKeyDER<PKeyObject>(key, EVP_parse_public_key);
}

PKeyObjectPtr UtilityImpl::importPrivateKeyPEM(absl::string_view key) {
  return importKeyPEM<PKeyObject>(key, PEM_read_bio_PrivateKey);
}

PKeyObjectPtr UtilityImpl::importPrivateKeyDER(absl::Span<const uint8_t> key) {
  return importKeyDER<PKeyObject>(key, EVP_parse_private_key);
}

const EVP_MD* UtilityImpl::getHashFunction(absl::string_view name) {
  const std::string hash = absl::AsciiStrToLower(name);

  // Hash algorithms set refers
  // https://github.com/google/boringssl/blob/main/include/openssl/digest.h
  if (hash == "sha1") {
    return EVP_sha1();
  } else if (hash == "sha224") {
    return EVP_sha224();
  } else if (hash == "sha256") {
    return EVP_sha256();
  } else if (hash == "sha384") {
    return EVP_sha384();
  } else if (hash == "sha512") {
    return EVP_sha512();
  } else {
    return nullptr;
  }
}

// Register the crypto utility singleton.
static Crypto::ScopedUtilitySingleton* utility_ =
    new Crypto::ScopedUtilitySingleton(std::make_unique<Crypto::UtilityImpl>());

} // namespace Crypto
} // namespace Common
} // namespace Envoy
