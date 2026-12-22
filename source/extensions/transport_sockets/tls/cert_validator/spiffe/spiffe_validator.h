#pragma once

#include <array>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls_spiffe_validator_config.pb.h"
#include "envoy/network/transport_socket.h"
#include "envoy/ssl/context.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/private_key/private_key.h"
#include "envoy/ssl/ssl_socket_extended_info.h"

#include "source/common/common/c_smart_ptr.h"
#include "source/common/common/logger.h"
#include "source/common/common/matchers.h"
#include "source/common/config/datasource.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/tls/cert_validator/cert_validator.h"
#include "source/common/tls/cert_validator/san_matcher.h"
#include "source/common/tls/stats.h"

#include "openssl/sha.h"
#include "openssl/ssl.h"
#include "openssl/x509v3.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

using X509StorePtr = CSmartPtr<X509_STORE, X509_STORE_free>;

// Forward declared to keep this header independent of default_validator.h; only
// `shared_ptr`s to it are held below, which does not require a complete type.
struct CaCertList;

struct SpiffeData {
  // Mapping for "peer trust domain" -> "local trust domain" -> certificate.
  absl::flat_hash_map<std::string,
                      absl::flat_hash_map<std::string, CSmartPtr<X509_STORE, X509_STORE_free>>>
      trust_bundle_stores_;
  std::vector<bssl::UniquePtr<X509>> ca_certs_;
  // Pins the shared parsed-CA cache entries backing `ca_certs_` and the stores
  // above, so that a trust domain or a validator configured later with identical
  // trust bundle content reuses them instead of parsing the PEM again. This is
  // not needed to keep the certificates valid - both the X509s here and the ones
  // held by each X509_STORE are independently reference counted - it only keeps
  // the cache entry from being evicted while it is still in use. Empty for trust
  // bundles loaded from a SPIFFE bundle map, which are not PEM and not cached.
  std::vector<std::shared_ptr<CaCertList>> ca_cert_lists_;
  // SHA-256 of the inputs the fields above are parsed from: the trust domain to bundle mapping and
  // the raw bundle contents, including any CRLs. Used for the TLS session ID context.
  std::array<uint8_t, SHA256_DIGEST_LENGTH> trust_bundles_digest_{};
};

class SPIFFEValidator : public CertValidator, Logger::Loggable<Logger::Id::secret> {
public:
  SPIFFEValidator(SslStats& stats, Server::Configuration::CommonFactoryContext& context)
      : spiffe_data_(std::make_shared<SpiffeData>()), stats_(stats),
        time_source_(context.timeSource()) {};
  SPIFFEValidator(
      const Envoy::Ssl::CertificateValidationContextConfig* config,
      const envoy::extensions::transport_sockets::tls::v3::SPIFFECertValidatorConfig& message,
      SslStats& stats, Server::Configuration::CommonFactoryContext& context, Stats::Scope& scope,
      absl::Status& creation_status);

  ~SPIFFEValidator() override = default;

  // Tls::CertValidator
  absl::Status addClientValidationContext(SSL_CTX* context, bool require_client_cert) override;

  ValidationResults
  doVerifyCertChain(STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr callback,
                    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
                    SSL_CTX& ssl_ctx,
                    const CertValidator::ExtraValidationContext& validation_context, bool is_server,
                    absl::string_view host_name) override;

  absl::StatusOr<int> initializeSslContexts(std::vector<SSL_CTX*> contexts,
                                            bool provides_certificates,
                                            Stats::Scope& scope) override;

  void updateDigestForSessionId(bssl::ScopedEVP_MD_CTX& md, uint8_t hash_buffer[EVP_MAX_MD_SIZE],
                                unsigned hash_length) override;
  bool supportsSessionResumption() const override { return supports_session_resumption_; }
  std::optional<uint32_t> daysUntilFirstCertExpires() const override;
  std::string getCaFileName() const override { return ca_file_name_; }
  std::vector<Envoy::Ssl::CertificateDetailsPtr> getCaCertInformation() const override;

  // Utility functions
  X509_STORE* getTrustBundleStore(X509* leaf_cert, absl::string_view workload_trust_domain);
  static std::string extractTrustDomain(const std::string& san);
  static bool certificatePrecheck(X509* leaf_cert);
  OptRef<SpiffeData> getSpiffeData() const {
    if (bundle_provider_) {
      return makeOptRefFromPtr(bundle_provider_->data().get());
    }
    return makeOptRefFromPtr(spiffe_data_.get());
  };
  bool matchSubjectAltName(X509& leaf_cert);

private:
  bool verifyCertChainUsingTrustBundleStore(X509& leaf_cert, STACK_OF(X509)* cert_chain,
                                            X509_VERIFY_PARAM* verify_param,
                                            absl::string_view workload_trust_domain,
                                            absl::Span<const std::string> verify_san_list,
                                            std::string& error_details,
                                            std::vector<bssl::UniquePtr<X509>>& validated_chain);

  void initializeCertExpirationStats(Stats::Scope& scope);
  // The name of the CA certificate at index idx of the trust bundles, in its expiration gauge and
  // in the /certs admin output.
  std::string caCertName(size_t idx) const;

  bool allow_optional_client_certificate_{false};
  bool require_client_certificate_{true};
  bool allow_expired_certificate_{false};
  bool suppress_client_ca_list_{false};
  // False if the trust bundles are updated in place, or are selected per connection by workload
  // trust domain, since the session ID context reflects neither.
  bool supports_session_resumption_{true};

  std::string ca_file_name_;
  // The name of the validation context, which the names of the CA certificates start with.
  std::string ca_cert_name_;
  std::shared_ptr<SpiffeData> spiffe_data_;
  std::vector<SanMatcherPtr> subject_alt_name_matchers_;
  // SHA-256 of the settings, other than the trust bundles, that affect whether a peer certificate
  // is accepted, for the TLS session ID context.
  std::array<uint8_t, SHA256_DIGEST_LENGTH> config_digest_{};
  SslStats& stats_;
  TimeSource& time_source_;
  using SpiffeTrustBundles = Config::DataSource::ProviderSingleton<SpiffeData>;
  std::shared_ptr<SpiffeTrustBundles> bundle_map_;
  Config::DataSource::DataSourceProviderSharedPtr<SpiffeData> bundle_provider_;
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
