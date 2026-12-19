#pragma once

#include <cstdint>
#include <vector>

#include "envoy/buffer/buffer.h"

#include "source/common/crypto/crypto_impl.h"
#include "source/common/singleton/threadsafe_singleton.h"

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Common {
namespace Crypto {

/**
 * Output of a symmetric encryption.
 */
struct SymmetricEncryptionResult {
  // The encrypted data.
  std::vector<uint8_t> ciphertext;
  // The initialization vector used. Empty for algorithms without one.
  std::vector<uint8_t> iv;
  // The authentication tag. Empty for algorithms without one.
  std::vector<uint8_t> tag;
};

class Utility {
public:
  virtual ~Utility() = default;

  /**
   * Computes the SHA-256 digest of a buffer.
   * @param buffer the buffer.
   * @return a vector of bytes for the computed digest.
   */
  virtual std::vector<uint8_t> getSha256Digest(const Buffer::Instance& buffer) PURE;

  /**
   * Computes the SHA-256 digest of a contiguous chunk of data.
   * @param text the data to digest.
   * @return a vector of bytes for the computed digest.
   */
  virtual std::vector<uint8_t> getSha256Digest(absl::string_view text) PURE;

  /**
   * Computes the SHA-256 HMAC for a given key and message.
   * @param key the HMAC function key.
   * @param message string_view message data for the HMAC function.
   * @return a vector of bytes for the computed HMAC.
   */
  virtual std::vector<uint8_t> getSha256Hmac(absl::Span<const uint8_t> key,
                                             absl::string_view message) PURE;

  /**
   * Verify cryptographic signatures.
   * @param hash_function hash function name (including SHA1, SHA224, SHA256, SHA384, SHA512)
   * @param key CryptoObject containing EVP_PKEY public key (must be imported via importPublicKey())
   * @param signature signature bytes to verify
   * @param text clear text that was signed
   * @return absl::Status containing Ok if verification succeeds, or error status on failure
   * @note The key must be imported using importPublicKey() which supports both DER and PEM formats
   * @note Works with public keys imported from DER (PKCS#1) or PEM (PKCS#1/PKCS#8) formats
   */
  virtual absl::Status verifySignature(absl::string_view hash_function, PKeyObject& key,
                                       absl::Span<const uint8_t> signature,
                                       absl::Span<const uint8_t> text) PURE;

  /**
   * Sign data with a private key.
   * @param hash_function hash function name (including SHA1, SHA224, SHA256, SHA384, SHA512)
   * @param key CryptoObject containing EVP_PKEY private key (must be imported via
   * importPrivateKey())
   * @param text clear text to sign
   * @return absl::StatusOr<std::vector<uint8_t>> containing the signature on success, or error
   * status on failure
   * @note The key must be imported using importPrivateKey() which supports both DER and PEM formats
   * @note Works with private keys imported from DER (PKCS#8) or PEM (PKCS#1/PKCS#8) formats
   */
  virtual absl::StatusOr<std::vector<uint8_t>>
  sign(absl::string_view hash_function, PKeyObject& key, absl::Span<const uint8_t> text) PURE;

  /**
   * Encrypt data with an RSA public key.
   * @param algorithm JWA key encryption algorithm name (RFC 7518): RSA-OAEP, RSA-OAEP-256,
   * RSA-OAEP-384 or RSA-OAEP-512. RSA1_5 is not supported because its decryption errors can be
   * used as a padding oracle
   * @param key PKeyObject containing an RSA public key (imported via importPublicKey*())
   * @param plaintext data to encrypt
   * @return the ciphertext on success, or error status on failure
   */
  virtual absl::StatusOr<std::vector<uint8_t>>
  encryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                    absl::Span<const uint8_t> plaintext) PURE;

  /**
   * Decrypt data with an RSA private key.
   * @param algorithm JWA key encryption algorithm name, see encryptAsymmetric()
   * @param key PKeyObject containing an RSA private key (imported via importPrivateKey*())
   * @param ciphertext data to decrypt
   * @return the plaintext on success, or error status on failure
   */
  virtual absl::StatusOr<std::vector<uint8_t>>
  decryptAsymmetric(absl::string_view algorithm, PKeyObject& key,
                    absl::Span<const uint8_t> ciphertext) PURE;

  /**
   * Encrypt data with a symmetric key.
   * @param algorithm JWA algorithm name (RFC 7518): A128GCM, A192GCM, A256GCM (or the
   * A128GCMKW, A192GCMKW, A256GCMKW aliases), A128CBC-HS256, A192CBC-HS384 or A256CBC-HS512
   * @param key raw key. For the AES-CBC-HMAC algorithms this is the composite key: the MAC key
   * followed by the encryption key
   * @param plaintext data to encrypt
   * @param iv initialization vector for GCM (12 bytes) and CBC (16 bytes). A random one is
   * generated when empty
   * @param aad additional authenticated data
   * @return the ciphertext, initialization vector and authentication tag on success, or error
   * status on failure
   */
  virtual absl::StatusOr<SymmetricEncryptionResult>
  encryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                   absl::Span<const uint8_t> plaintext, absl::Span<const uint8_t> iv,
                   absl::Span<const uint8_t> aad) PURE;

  /**
   * Decrypt data with a symmetric key.
   * @param algorithm JWA algorithm name, see encryptSymmetric()
   * @param key raw key, see encryptSymmetric()
   * @param ciphertext data to decrypt
   * @param iv initialization vector used for encryption
   * @param aad additional authenticated data used for encryption
   * @param tag authentication tag produced by encryption
   * @return the plaintext on success, or error status on failure (including authentication
   * failures)
   */
  virtual absl::StatusOr<std::vector<uint8_t>>
  decryptSymmetric(absl::string_view algorithm, absl::Span<const uint8_t> key,
                   absl::Span<const uint8_t> ciphertext, absl::Span<const uint8_t> iv,
                   absl::Span<const uint8_t> aad, absl::Span<const uint8_t> tag) PURE;

  /**
   * Import public key from PEM format.
   * @param key Public key in PEM format
   * @return pointer to EVP_PKEY public key
   */
  virtual PKeyObjectPtr importPublicKeyPEM(absl::string_view key) PURE;

  /**
   * Import public key from DER format.
   * @param key Public key in DER format
   * @return pointer to EVP_PKEY public key
   */
  virtual PKeyObjectPtr importPublicKeyDER(absl::Span<const uint8_t> key) PURE;

  /**
   * Import private key from PEM format.
   * @param key Private key in PEM format
   * @return pointer to EVP_PKEY private key
   */
  virtual PKeyObjectPtr importPrivateKeyPEM(absl::string_view key) PURE;

  /**
   * Import private key from DER format.
   * @param key Private key in DER format
   * @return pointer to EVP_PKEY private key
   */
  virtual PKeyObjectPtr importPrivateKeyDER(absl::Span<const uint8_t> key) PURE;
};

using UtilitySingleton = InjectableSingleton<Utility>;
using ScopedUtilitySingleton = ScopedInjectableLoader<Utility>;

} // namespace Crypto
} // namespace Common
} // namespace Envoy
