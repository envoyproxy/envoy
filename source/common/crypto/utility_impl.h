#pragma once

#include "source/common/crypto/crypto_impl.h"
#include "source/common/crypto/utility.h"

#include "absl/types/span.h"
#include "openssl/bio.h"
#include "openssl/bytestring.h"
#include "openssl/hmac.h"
#include "openssl/sha.h"

namespace Envoy {
namespace Common {
namespace Crypto {

class UtilityImpl : public Envoy::Common::Crypto::Utility {
public:
  std::vector<uint8_t> getSha256Digest(const Buffer::Instance& buffer) override;
  std::vector<uint8_t> getSha256Digest(absl::string_view text) override;
  std::vector<uint8_t> getSha256Hmac(absl::Span<const uint8_t> key,
                                     absl::string_view message) override;
  absl::Status verifySignature(absl::string_view hash_function, PKeyObject& key,
                               absl::Span<const uint8_t> signature,
                               absl::Span<const uint8_t> text) override;
  absl::StatusOr<std::vector<uint8_t>> sign(absl::string_view hash_function, PKeyObject& key,
                                            absl::Span<const uint8_t> text) override;
  absl::StatusOr<std::vector<uint8_t>>
  encryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                    absl::Span<const uint8_t> plaintext) override;
  absl::StatusOr<std::vector<uint8_t>>
  decryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                    absl::Span<const uint8_t> ciphertext) override;
  absl::StatusOr<SymmetricEncryptionResult>
  encryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                   absl::Span<const uint8_t> plaintext, absl::Span<const uint8_t> iv,
                   absl::Span<const uint8_t> aad) override;
  absl::StatusOr<std::vector<uint8_t>>
  decryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                   absl::Span<const uint8_t> ciphertext, absl::Span<const uint8_t> iv,
                   absl::Span<const uint8_t> aad, absl::Span<const uint8_t> tag) override;
  PKeyObjectPtr importPublicKeyPEM(absl::string_view key) override;
  PKeyObjectPtr importPublicKeyDER(absl::Span<const uint8_t> key) override;
  PKeyObjectPtr importPrivateKeyPEM(absl::string_view key) override;
  PKeyObjectPtr importPrivateKeyDER(absl::Span<const uint8_t> key) override;

private:
  const EVP_MD* getHashFunction(absl::string_view name);
};

} // namespace Crypto
} // namespace Common
} // namespace Envoy
