#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"
#include "envoy/singleton/instance.h"
#include "envoy/singleton/manager.h"
#include "envoy/ssl/context.h"
#include "envoy/ssl/parsed_x509_name.h"
#include "envoy/ssl/tls_certificate_config.h"

#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/common/utility.h"

#include "absl/container/flat_hash_map.h"
#include "absl/functional/function_ref.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "openssl/sha.h"
#include "openssl/ssl.h"
#include "openssl/x509v3.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace Utility {

Envoy::Ssl::CertificateDetailsPtr certificateDetails(X509* cert, const std::string& path,
                                                     TimeSource& time_source);

/**
 * Determines whether the given name matches 'pattern' which may optionally begin with a wildcard
 * or contain a wildcard inside the pattern's first label.
 * See: https://www.rfc-editor.org/rfc/rfc6125#section-6.4.3.
 * @param dns_name the DNS name to match
 * @param pattern the pattern to match against (*.example.com) or (test*.example.com)
 * @return true if the san matches pattern
 */
bool dnsNameMatch(absl::string_view dns_name, absl::string_view pattern);

/**
 * Determines whether the given DNS label matches 'pattern' which may contain a wildcard. e.g.,
 * patterns "baz*" and "*baz" and "b*z" would match DNS labels "baz1" and "foobaz" and "buzz",
 * respectively.
 * @param dns_label the DNS name label to match in lower case
 * @param pattern the pattern to match against in lower case
 * @return true if the dns_label matches pattern
 */
bool labelWildcardMatch(absl::string_view dns_label, absl::string_view pattern);

/**
 * Validates whether the given string is a valid bare ASCII DNS hostname suitable for TLS SNI
 * (RFC 1035 / RFC 1123 / RFC 6066 section 3).
 *
 * Accepts single-label hostnames (e.g., "localhost") and an optional single trailing dot
 * (e.g., "example.com."). Enforces a maximum length of 253 bytes (excluding the optional trailing
 * dot), label lengths of 1..63 bytes, ASCII alphanumeric and hyphen characters with alphanumeric
 * label boundaries, and rejects IP literals (IPv6 via character checks and IPv4 / all-numeric
 * hostnames via RFC 3696 section 2).
 *
 * @param hostname the hostname to validate
 * @return true if hostname is a valid ASCII DNS hostname
 */
bool isValidDnsHostname(absl::string_view hostname);

/**
 * Validates and normalizes a bare ASCII DNS hostname suitable for TLS SNI.
 * Strips an optional single trailing dot and converts ASCII letters to lowercase.
 *
 * @param hostname the hostname to validate and normalize
 * @return lowercased hostname without trailing dot, or std::nullopt if invalid
 */
std::optional<std::string> normalizeDnsHostname(absl::string_view hostname);

/**
 * Retrieves the serial number of a certificate.
 * @param cert the certificate
 * @return std::string the serial number field of the certificate. Returns "" if
 *         there is no serial number.
 */
std::string getSerialNumberFromCertificate(X509& cert);

/**
 * Computes the SHA-256 digest of a certificate and returns it as a hex-encoded string.
 * @param cert the certificate
 * @return std::string the hex-encoded SHA-256 digest of the certificate.
 */
std::string getSha256DigestFromCertificate(X509& cert);

/**
 * Computes the SHA-1 digest of a certificate and returns it as a hex-encoded string.
 * @param cert the certificate
 * @return std::string the hex-encoded SHA-1 digest of the certificate.
 */
std::string getSha1DigestFromCertificate(X509& cert);

/**
 * Hashes the data of a certificate, which names the certificates and CA certificates that are
 * configured without a name.
 * @param data the data that holds a certificate, such as a PEM certificate chain.
 * @return std::string the first 8 hex digits of the SHA-256 digest of the data.
 */
std::string generateCertificateHash(absl::string_view data);

/**
 * Maps a stack of x509 certificates to a vector of strings extracted from the certificates.
 * @param stack the stack of certificates
 * @param field_extractor the function to extract the field from each certificate.
 * @return std::vector<std::string> returns the list of fields extracted from the certificates.
 */
std::vector<std::string> mapX509Stack(stack_st_X509& stack,
                                      std::function<std::string(X509&)> field_extractor);

/**
 * Retrieves the subject alternate names of a certificate.
 * @param cert the certificate
 * @param type type of subject alternate name
 * @return std::vector returns the list of subject alternate names.
 */
std::vector<std::string> getSubjectAltNames(X509& cert, int type);

/**
 * Converts the Subject Alternate Name to string.
 * @param general_name the subject alternate name
 * @return std::string returns the string representation of subject alt names.
 */
std::string generalNameAsString(const GENERAL_NAME* general_name);

/**
 * Retrieves the issuer from certificate.
 * @param cert the certificate
 * @return std::string the issuer field for the certificate.
 */
std::string getIssuerFromCertificate(X509& cert);

/**
 * Retrieves the subject from certificate.
 * @param cert the certificate
 * @return std::string the subject field for the certificate.
 */
std::string getSubjectFromCertificate(X509& cert);

/**
 * Parse the well-known attribute values of issuer from certificate.
 * @param cert the certificate
 * @return Envoy::Ssl::ParsedX509NameConstSharedPtr the struct contains the parsed values.
 */
Envoy::Ssl::ParsedX509NamePtr parseIssuerFromCertificate(X509& cert);

/**
 * Parse the well-known attribute values of subject from certificate.
 * @param cert the certificate
 * @return Envoy::Ssl::ParsedX509NameConstSharedPtr the struct contains the parsed values.
 */
Envoy::Ssl::ParsedX509NamePtr parseSubjectFromCertificate(X509& cert);

/**
 * Retrieves the extension OIDs from certificate.
 * @param cert the certificate
 * @return std::vector returns the string list of ASN.1 object identifiers.
 */
std::vector<std::string> getCertificateExtensionOids(X509& cert);

/**
 * Retrieves the value of a specific X509 extension from the cert, if present.
 * @param cert the certificate.
 * @param extension_name the name of the extension to extract in dotted number format
 * @return absl::string_view the DER-encoded value of the extension field or empty if not present.
 */
absl::string_view getCertificateExtensionValue(X509& cert, absl::string_view extension_name);

/**
 * Returns the seconds since unix epoch of the expiration time of this certificate.
 * @param cert the certificate
 * @return the seconds since unix epoch as a duration, or max duration if cert is null.
 */
std::chrono::seconds getExpirationUnixTime(const X509* cert);

/**
 * Returns the days until this certificate is valid.
 * @param cert the certificate
 * @param time_source the time source to use for current time calculation.
 * @return the number of days till this certificate is valid, the value is set when not expired.
 */
std::optional<uint32_t> getDaysUntilExpiration(const X509* cert, TimeSource& time_source);

/**
 * Returns the time from when this certificate is valid.
 * @param cert the certificate.
 * @return time from when this certificate is valid.
 */
SystemTime getValidFrom(const X509& cert);

/**
 * Returns the time when this certificate expires.
 * @param cert the certificate.
 * @return time after which the certificate expires.
 */
SystemTime getExpirationTime(const X509& cert);

/**
 * Returns the last crypto error from ERR_get_error(), or `std::nullopt`
 * if the error stack is empty.
 * @return std::string error message
 */
std::optional<std::string> getLastCryptoError();

/**
 * Adds a field to the digest of a TLS session context ID. With `prefix_type_and_length`, the type
 * and the length of the field precede its bytes, so that no two different sequences of fields hash
 * the same bytes.
 * @param md the digest to update.
 * @param prefix_type_and_length whether to hash the type and the length of the field.
 * @param type the type of the field, unique among the fields that the same digest covers.
 * @param data the bytes of the field.
 * @param length the number of bytes of the field.
 */
void updateDigestForSessionIdField(bssl::ScopedEVP_MD_CTX& md, bool prefix_type_and_length,
                                   uint8_t type, const void* data, size_t length);

/**
 * Returns error string corresponding error code derived from OpenSSL.
 * @param err error code
 * @return string message corresponding error code.
 */
absl::string_view getErrorDescription(int err);

/**
 * Extracts the X509 certificate validation error information.
 *
 * @param ctx the store context
 * @return the error details
 */
std::string getX509VerificationErrorInfo(X509_STORE_CTX* ctx);

/**
 * Returns a list of all Subject Alternative Names from the certificate.
 * @param cert the certificate
 * @return std::vector returns the list of subject alternate names as strings.
 */
std::vector<std::string> getCertificateSansForLogging(X509* cert);

/**
 * Returns a list of all CRL Distribution Points from the certificate.
 * @param cert the certificate
 * @return std::vector returns the list of CRL distribution points as strings.
 */
std::vector<std::string> getCertificateCrlDpsForLogging(X509* cert);

/**
 * Extracts at most one CompliancePolicy from a TlsParameters proto. Returns nullopt when none are
 * set, and the first policy when exactly one is set. Cardinality is enforced by the proto's
 * max_items rule, so more than one is only reachable for protos built without PGV validation and
 * logs an ENVOY_BUG.
 */
std::optional<envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy>
compliancePolicyFromProto(
    const envoy::extensions::transport_sockets::tls::v3::TlsParameters& params);

/**
 * Validates cipher_suites, ecdh_curves, and signature_algorithms strings against ssl_ctx,
 * returning an error if BoringSSL rejects any of them. Skips empty strings. On cipher_suites
 * failure, retries each token individually to produce a detailed bad-cipher list in the error.
 */
absl::Status validateCipherCurveAndSigalgsOnSslCtx(absl::string_view cipher_suites,
                                                   absl::string_view ecdh_curves,
                                                   absl::string_view signature_algorithms,
                                                   SSL_CTX* ssl_ctx);

/**
 * Maps a CompliancePolicy proto enum to the corresponding BoringSSL constant. Returns an error
 * for unknown values, which can occur when newer proto values arrive via xDS before code handles
 * them.
 */
absl::StatusOr<ssl_compliance_policy_t> compliancePolicyToSslPolicy(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy);

/**
 * Maps a TlsProtocol proto enum to a BoringSSL version constant (e.g. TLS1_2_VERSION).
 * TLS_AUTO maps to default_version. Unknown values return default_version and log an ENVOY_BUG.
 */
unsigned tlsVersionFromProto(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::TlsProtocol version,
    unsigned default_version);

/**
 * Maps policy to its BoringSSL constant and applies it to ssl_ctx. Compliance policies must be
 * applied after all other TLS parameters, since they may override them.
 */
absl::Status applyCompliancePolicyToSslCtx(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy,
    SSL_CTX* ssl_ctx);

/**
 * Per-connection twin of applyCompliancePolicyToSslCtx, for use after SSL_set_SSL_CTX, which
 * transfers only certificate material and so leaves the policy unapplied.
 */
absl::Status applyCompliancePolicyToSsl(
    envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy,
    SSL* ssl);

/**
 * Applies params to a single connection. Fields a custom handshaker provides (per the two
 * capability flags) are skipped, and the compliance policy is applied last.
 */
absl::Status applyTlsParamsToSsl(const Ssl::TlsParams& params, bool provides_ciphers_and_curves,
                                 bool provides_sigalgs, SSL* ssl);

/**
 * Like applyTlsParamsToSsl, for a connection that must not fall back to the TLS library's defaults:
 * if params cannot be applied, the connection's handshake is made to fail.
 */
absl::Status applyTlsParamsToSslOrFailHandshake(const Ssl::TlsParams& params,
                                                bool provides_ciphers_and_curves,
                                                bool provides_sigalgs, SSL* ssl);

/**
 * The subset of certificate-level params that Envoy is responsible for applying. Fields a custom
 * handshaker owns (per its capabilities) are returned empty so callers skip them rather than
 * overwriting the handshaker's configuration. The references alias params, which must outlive them.
 */
struct EffectiveTlsParams {
  const std::string& cipher_suites;
  const std::string& ecdh_curves;
  const std::string& signature_algorithms;
};

EffectiveTlsParams effectiveTlsParams(const Ssl::TlsParams& params,
                                      bool provides_ciphers_and_curves, bool provides_sigalgs);

} // namespace Utility

// Process-wide cache that shares one parsed copy of each distinct PEM blob across all TLS contexts.
// Entries are keyed by the PEM's SHA-256 digest and held as weak_ptrs.
//   - Lookups and inserts run on the main thread only.
//   - Each entry's deleter erases its key when the last reference is released. That can happen on
//     any thread, so the map is guarded by a mutex.
//   - Each entry holds the cache, so the cache outlives every entry handed out from it.
//   - BoringSSL reference counts the parsed objects, so each SSL_CTX or X509_STORE keeps them valid
//     independent of this cache.
template <class T, class Deleter = std::default_delete<T>>
class SharedPemCache : public Singleton::Instance,
                       public std::enable_shared_from_this<SharedPemCache<T, Deleter>> {
public:
  using Key = std::array<uint8_t, SHA256_DIGEST_LENGTH>;
  using ParseFn = absl::FunctionRef<absl::StatusOr<std::unique_ptr<T, Deleter>>()>;

  // Returns the shared entry for `pem`, calling `parse` and caching its result on a miss. A parse
  // error is returned to the caller and nothing is cached.
  absl::StatusOr<std::shared_ptr<T>> getOrCreate(absl::string_view pem, ParseFn parse) {
    ASSERT_IS_MAIN_OR_TEST_THREAD();
    Key key;
    SHA256(reinterpret_cast<const uint8_t*>(pem.data()), pem.size(), key.data());
    {
      absl::MutexLock lock(mutex_);
      if (auto it = entries_.find(key); it != entries_.end()) {
        if (std::shared_ptr<T> existing = it->second.lock(); existing != nullptr) {
          return existing;
        }
      }
    }

    // Parse without holding the lock. Inserts only happen on the main thread, so no other
    // caller can add this key in the meantime.
    absl::StatusOr<std::unique_ptr<T, Deleter>> parsed = parse();
    if (!parsed.ok()) {
      return parsed.status();
    }
    Deleter deleter = parsed->get_deleter();
    std::shared_ptr<T> entry(parsed->release(),
                             Releaser{this->shared_from_this(), key, std::move(deleter)});
    absl::MutexLock lock(mutex_);
    entries_[key] = entry;
    ENVOY_LOG_MISC(debug, "tls: cached parsed PEM entry, {} entries", entries_.size());
    return entry;
  }

  // Number of distinct entries currently referenced by at least one context. Exposed for testing.
  size_t size() const {
    absl::MutexLock lock(mutex_);
    return entries_.size();
  }

private:
  // Deleter for entries handed out by getOrCreate().
  struct Releaser {
    std::shared_ptr<SharedPemCache> cache;
    Key key;
    Deleter deleter;

    void operator()(T* value) {
      cache->erase(key);
      deleter(value);
    }
  };

  // Erases `key` unless it has already been replaced by a live entry, which happens when the key
  // is re-added on the main thread while the previous entry's last reference is being released.
  void erase(const Key& key) {
    absl::MutexLock lock(mutex_);
    if (auto it = entries_.find(key); it != entries_.end() && it->second.expired()) {
      entries_.erase(it);
      ENVOY_LOG_MISC(debug, "tls: released parsed PEM entry, {} entries", entries_.size());
    }
  }

  mutable absl::Mutex mutex_;
  absl::flat_hash_map<Key, std::weak_ptr<T>> entries_ ABSL_GUARDED_BY(mutex_);
};

// The CRLs parsed from a single CRL PEM blob, which may hold more than one. Shared between every
// TLS context that references identical CRL content, so the parsed structures - which can be tens
// of megabytes for CRLs with many revoked entries - are materialized in memory only once.
using CrlList = std::vector<bssl::UniquePtr<X509_CRL>>;
using CrlListSharedPtr = std::shared_ptr<CrlList>;
using CrlCache = SharedPemCache<CrlList>;

// Parses every CRL in `crl_pem`. `crl_path` is only used to build the error message.
absl::StatusOr<std::unique_ptr<CrlList>> parseCrlList(absl::string_view crl_pem,
                                                      absl::string_view crl_path);

// Returns the process-wide CRL cache, creating it on first use.
std::shared_ptr<CrlCache> getCrlCache(Singleton::Manager& singleton_manager);

// The certificates - and any CRLs, since a trusted CA PEM blob is allowed to carry both - parsed
// from a single trusted CA PEM blob. Shared between every TLS context that references identical CA
// content, which is the common shape for upstream clusters that share a trust root. Only the
// immutable parsed material is shared. With `envoy.reloadable_features.share_tls_ca_store`,
// contexts whose store needs nothing beyond this blob also share one filled X509_STORE per flag
// combination.
struct CaCertList {
  std::vector<bssl::UniquePtr<X509>> certs;
  std::vector<bssl::UniquePtr<X509_CRL>> crls;

  // Returns a new reference to the X509_STORE holding `certs` and `crls` with the flags implied by
  // the arguments, filling it on first use.
  bssl::UniquePtr<X509_STORE> sharedStore(bool allow_expired, bool only_verify_leaf_crl);

private:
  absl::Mutex stores_mutex_;
  // Indexed by (allow_expired << 1) | only_verify_leaf_crl.
  std::array<bssl::UniquePtr<X509_STORE>, 4> stores_ ABSL_GUARDED_BY(stores_mutex_);
};
using CaCertListSharedPtr = std::shared_ptr<CaCertList>;

// Adds every certificate and CRL in `ca_certs` to `store` and sets the matching verify flags.
void fillCaStore(X509_STORE* store, const CaCertList& ca_certs, bool allow_expired,
                 bool only_verify_leaf_crl);
using CaCertCache = SharedPemCache<CaCertList>;

// Parses a trusted CA blob. `ca_path` is only used to build the error message. Returns an error if
// `ca_pem` cannot be parsed or contains no certificate.
absl::StatusOr<std::unique_ptr<CaCertList>> parseCaCertList(absl::string_view ca_pem,
                                                            absl::string_view ca_path);

// Returns the process-wide trusted CA cache, creating it on first use.
std::shared_ptr<CaCertCache> getCaCertCache(Singleton::Manager& singleton_manager);

// The local certificate chain - the leaf plus any intermediates - parsed from a single
// certificate-chain PEM blob. Shared between every TLS context that references identical chain
// content, such as a cluster whose transport socket matches carry the same client certificate.
struct CertChain {
  bssl::UniquePtr<X509> leaf;
  std::vector<bssl::UniquePtr<X509>> intermediates;
};
using CertChainSharedPtr = std::shared_ptr<CertChain>;
using CertChainCache = SharedPemCache<CertChain>;

// Parses a certificate chain. `cert_path` is only used to build the error message.
absl::StatusOr<std::unique_ptr<CertChain>> parseCertChain(absl::string_view cert_pem,
                                                          absl::string_view cert_path);

// Returns the process-wide certificate-chain cache, creating it on first use.
std::shared_ptr<CertChainCache> getCertChainCache(Singleton::Manager& singleton_manager);

// A parsed private key, shared between every TLS context that references identical unencrypted key
// content.
using PrivateKeySharedPtr = std::shared_ptr<EVP_PKEY>;
using PrivateKeyCache = SharedPemCache<EVP_PKEY, bssl::UniquePtr<EVP_PKEY>::deleter_type>;

// Parses a private key, decrypting it with `password` if non-empty, and in FIPS mode verifies that
// it passes the pairwise consistency test. `key_path` is only used to build the error message.
absl::StatusOr<bssl::UniquePtr<EVP_PKEY>> parsePrivateKey(absl::string_view key_pem,
                                                          absl::string_view key_path,
                                                          const std::string& password,
                                                          bool fips_mode);

// In FIPS mode, verifies that `pkey` passes the pairwise consistency test.
absl::Status checkPrivateKey(const bssl::UniquePtr<EVP_PKEY>& pkey, absl::string_view key_path,
                             bool fips_mode);

// Returns the process-wide private-key cache, creating it on first use.
std::shared_ptr<PrivateKeyCache> getPrivateKeyCache(Singleton::Manager& singleton_manager);

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
