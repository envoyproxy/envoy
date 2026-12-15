#pragma once

#include <openssl/safestack.h>

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/network/transport_socket.h"
#include "envoy/ssl/context.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/private_key/private_key.h"
#include "envoy/ssl/ssl_socket_extended_info.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/matchers.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/tls/cert_validator/cert_validator.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/tls/stats.h"
#include "source/common/tls/utility.h"

#include "absl/container/inlined_vector.h"
#include "absl/synchronization/mutex.h"
#include "openssl/ssl.h"
#include "openssl/x509v3.h"

#ifdef ENVOY_ENABLE_QUIC
#include "quiche/quic/core/crypto/proof_source.h"
#endif

namespace Envoy {
#ifndef OPENSSL_IS_BORINGSSL
#error Envoy requires BoringSSL
#endif

namespace Ssl {

const int EC_CURVE_INVALID_NID = -1;

// EVP_PKEY_* key types.
using PkeyTypeVector = absl::InlinedVector<int, 4>;

struct TlsContext {
  // Each certificate specified for the context has its own SSL_CTX. `SSL_CTXs`
  // are identical with the exception of certificate material, and can be
  // safely substituted via SSL_set_SSL_CTX() during the
  // SSL_CTX_set_select_certificate_cb() callback following ClientHello.
  bssl::UniquePtr<SSL_CTX> ssl_ctx_;
  // Per-certificate TLS params applied to the SSL* after SSL_set_SSL_CTX, which only transfers
  // certificate material and does not propagate cipher/version/curve settings.
  std::optional<Ssl::TlsParams> tls_params_;
  // Mirrors ContextImpl::capabilities_ so applyTlsParamsToSsl can skip fields that a custom
  // handshaker manages instead of BoringSSL.
  bool provides_ciphers_and_curves_{false};
  bool provides_sigalgs_{false};
  bssl::UniquePtr<X509> cert_chain_;
  std::string cert_chain_file_path_;
  // The name of the certificate in the certificate stats and the /certs admin output.
  std::string certificate_name_;
  std::unique_ptr<OcspResponseWrapper> ocsp_response_;
  // We initialize the curve name variable to EC_CURVE_INVALID_NID which is used as a sentinel value
  // for "not an ECDSA context".
  CurveNID ec_group_curve_name_ = EC_CURVE_INVALID_NID;
  // The EVP_PKEY_* type of the certificate's public key.
  int pkey_type_ = EVP_PKEY_NONE;
  // The size of the certificate's public key in bits, as returned by EVP_PKEY_bits(): the modulus
  // size for RSA and the curve size for ECDSA.
  int pkey_bits_ = 0;
  bool is_must_staple_{};
  // The ssl.certificate.<cert_name>.selected counter of a server certificate, incremented each time
  // the certificate is selected for a connection. Null for client certificates. It belongs to the
  // certificate stats scope of the context that owns this TlsContext, so it is only valid while
  // that context is.
  Stats::Counter* selected_counter_{};
  // The ssl.ocsp_staple_responses and ssl.ocsp_staple_omitted counters of the context that owns
  // this TlsContext. When the TLS library selects this certificate from credentials for a client
  // that requested OCSP stapling, one of them counts whether its response was stapled. Null for
  // client certificates.
  Stats::Counter* ocsp_staple_responses_counter_{};
  Stats::Counter* ocsp_staple_omitted_counter_{};
  Ssl::PrivateKeyMethodProviderSharedPtr private_key_method_provider_;
  // The parsed certificate chain and private key, held for this context's lifetime so that cached
  // entries stay reusable by sibling contexts and the next xDS generation.
  Extensions::TransportSockets::Tls::CertChainSharedPtr shared_cert_chain_;
  Extensions::TransportSockets::Tls::PrivateKeySharedPtr shared_private_key_;
  // This certificate as SSL_CREDENTIALs, so that the TLS library can select it from several
  // (see Ssl::SelectedCertificate): without its OCSP response, and with it if it has one. Null if
  // the certificate can't be selected that way. See buildCredentials().
  bssl::UniquePtr<SSL_CREDENTIAL> credential_;
  bssl::UniquePtr<SSL_CREDENTIAL> stapling_credential_;

#ifdef ENVOY_ENABLE_QUIC
  quiche::QuicheReferenceCountedPointer<quic::ProofSource::Chain> quic_cert_;
  std::shared_ptr<quic::CertificatePrivateKey> quic_private_key_;
#endif

  std::string getCertChainFileName() const { return cert_chain_file_path_; };
  // Returns the cipher suite `cipher_id` if it is enabled and can be used by a client with the
  // maximum version `client_version`, or else nullptr.
  const SSL_CIPHER* getEnabledCipher(uint16_t cipher_id, uint16_t client_version) const;
  Envoy::Ssl::PrivateKeyMethodProviderSharedPtr getPrivateKeyMethodProvider() {
    return private_key_method_provider_;
  }
  // When non-null, the cache shares the parsed material across contexts with
  // identical PEM; null selects a per-context parse.
  absl::Status loadCertificateChain(const std::string& data, const std::string& data_path,
                                    Extensions::TransportSockets::Tls::CertChainCache* cache);
  absl::Status loadPrivateKey(const std::string& data, const std::string& data_path,
                              const std::string& password, bool fips_mode,
                              Extensions::TransportSockets::Tls::PrivateKeyCache* cache);
  absl::Status loadPkcs12(const std::string& data, const std::string& data_path,
                          const std::string& password, bool fips_mode);

  // Builds credential_, and stapling_credential_ if there's an OCSP response, from the certificate
  // chain, the private key or private key method, and the OCSP response, which must all be loaded.
  // The credentials sign with the TLS library's default signing algorithms, since they don't
  // inherit the context's, so this must only be called when those are the default.
  absl::Status buildCredentials();

  // Returns the TLS context whose credential is `credential`, or nullptr if it isn't one built by
  // buildCredentials().
  static const TlsContext* fromCredential(const SSL_CREDENTIAL* credential);

  // Returns the credential that staples the OCSP response if `staple`, or the one that doesn't, or
  // nullptr if there's none.
  const SSL_CREDENTIAL* credential(bool staple) const {
    return staple ? stapling_credential_.get() : credential_.get();
  }
};
} // namespace Ssl

namespace Extensions {
namespace TransportSockets {
namespace Tls {

class ContextImpl : public virtual Envoy::Ssl::Context,
                    protected Logger::Loggable<Logger::Id::config> {
public:
  virtual absl::StatusOr<bssl::UniquePtr<SSL>>
  newSsl(const Network::TransportSocketOptionsConstSharedPtr& options,
         Upstream::HostDescriptionConstSharedPtr host);

  /**
   * Logs successful TLS handshake and updates stats.
   * @param ssl the connection to log
   */
  void logHandshake(SSL* ssl) const;

  SslStats& stats() { return stats_; }

  /**
   * The global SSL-library index used for storing a pointer to the SslExtendedSocketInfo
   * class in the SSL instance, for retrieval in callbacks.
   */
  static int sslExtendedSocketInfoIndex();

  static int sslSocketIndex();
  // Ssl::Context
  std::optional<uint32_t> daysUntilFirstCertExpires() const override;
  std::vector<Envoy::Ssl::CertificateDetailsPtr> getCaCertInformation() const override;
  std::vector<Envoy::Ssl::CertificateDetailsPtr> getCertChainInformation() const override;
  std::optional<uint64_t> secondsUntilFirstOcspResponseExpires() const override;

  std::vector<Ssl::PrivateKeyMethodProviderSharedPtr> getPrivateKeyMethodProviders();

  // Validate cert asynchronously for a QUIC connection.
  ValidationResults customVerifyCertChainForQuic(
      STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr callback, bool is_server,
      const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
      const CertValidator::ExtraValidationContext& validation_context,
      const std::string& host_name);

  static void keylogCallback(const SSL* ssl, const char* line);

  // Apply the configured local/remote IP-list filters and, if they match,
  // write a single NSS Key Log line. Shared by the TCP TLS key log callback
  // and by the QUIC TLS key log callback in EnvoyTlsServerHandshaker. The
  // call is a no-op when no key log file has been opened.
  void maybeWriteKeyLog(const char* line, const Network::Address::Instance* local_addr,
                        const Network::Address::Instance* remote_addr) const;

protected:
  friend class ContextImplPeer;

  ContextImpl(
      Stats::Scope& scope, const Envoy::Ssl::ContextConfig& config,
      const std::vector<std::reference_wrapper<const Ssl::TlsCertificateConfig>>& tls_certificates,
      Server::Configuration::CommonFactoryContext& factory_context,
      Ssl::ContextAdditionalInitFunc additional_init, absl::Status& creation_status);

  /**
   * The global SSL-library index used for storing a pointer to the context
   * in the SSL instance, for retrieval in callbacks.
   */
  static int sslContextIndex();

  // A SSL_CTX_set_custom_verify callback for asynchronous cert validation.
  static enum ssl_verify_result_t customVerifyCallback(SSL* ssl, uint8_t* out_alert);

  // A SSL_CTX_set_info_callback callback that saves the signature algorithm of the local
  // handshake signature for logHandshake(), as BoringSSL discards it once the handshake is done,
  // and counts the certificate that the TLS library selected from credentials.
  static void infoCallback(const SSL* ssl, int type, int value);

  bool parseAndSetAlpn(const std::vector<std::string>& alpn, SSL& ssl, absl::Status& parse_status);
  std::vector<uint8_t> parseAlpnProtocols(const std::string& alpn_protocols,
                                          absl::Status& parse_status);

  // Increments the "<name>.<value>" counter of the scope, with the value as its tag_name tag.
  void incCounter(const Stats::StatName name, const Stats::StatName tag_name,
                  absl::string_view value, const Stats::StatName fallback) const;

  // Helper function to validate cert for TCP connections asynchronously.
  ValidationResults customVerifyCertChain(
      Envoy::Ssl::SslExtendedSocketInfo* extended_socket_info,
      const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options, SSL* ssl);

  void populateServerNamesMap(Ssl::TlsContext& ctx, const int pkey_id);

  absl::Status setCompliancePolicy(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::CompliancePolicy policy);

  // The scope of the per-certificate stats of this context, ssl.certificate.<cert_name>.*, for its
  // certificates and the CA certificates of its validator.
  Stats::Scope& certificateStatsScope() const {
    return certificate_stats_scope_ != nullptr ? *certificate_stats_scope_ : scope_;
  }

  // A scope with the prefix of the scope that the context is created in, so the per-certificate
  // stats keep their names, but released with the context. The stats of certificates that are no
  // longer configured are then removed, instead of lasting as long as the listener or cluster.
  // Another context that has the same certificate names shares the stats, so their values carry
  // over to the context that replaces this one. Null if the runtime guard is off, and then the
  // stats are in scope_. Declared before the members that hold references to the stats, so it
  // outlives them.
  const Stats::ScopeSharedPtr certificate_stats_scope_;

  // This is always non-empty, with the first context used for all new SSL
  // objects. For server contexts, once we have ClientHello, we
  // potentially switch to a different CertificateContext based on certificate
  // selection.
  std::vector<Ssl::TlsContext> tls_contexts_;
  CertValidatorPtr cert_validator_;
  Stats::Scope& scope_;
  SslStats stats_;
  std::vector<uint8_t> parsed_alpn_protocols_;
  bssl::UniquePtr<X509> cert_chain_;
  std::string cert_chain_file_path_;
  Server::Configuration::CommonFactoryContext& factory_context_;
  const unsigned tls_max_version_;
  // Server-wide shared TLS stat name builtins, kept alive for this context's lifetime.
  const std::shared_ptr<TlsBuiltinStatNames> builtin_stat_names_;
  const Ssl::HandshakerCapabilities capabilities_;
  const Network::Address::IpList tls_keylog_local_;
  const Network::Address::IpList tls_keylog_remote_;
  AccessLog::AccessLogFileSharedPtr tls_keylog_file_;
};

using ContextImplSharedPtr = std::shared_ptr<ContextImpl>;

class ServerContextFactory : public Envoy::Config::UntypedFactory {
public:
  std::string category() const override { return "envoy.ssl.server_context_factory"; }
  virtual absl::StatusOr<Ssl::ServerContextSharedPtr>
  createServerContext(Stats::Scope& scope, const Envoy::Ssl::ServerContextConfig& config,
                      Server::Configuration::CommonFactoryContext& factory_context,
                      Ssl::ContextAdditionalInitFunc additional_init) PURE;
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
