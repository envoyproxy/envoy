#pragma once

#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.h"
#include "envoy/network/transport_socket.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/handshaker.h"
#include "envoy/ssl/tls_certificate_config.h"

#include "source/common/common/assert.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/quic/quic_transport_socket_factory.h"
#include "source/common/tls/server_ssl_socket.h"

namespace Envoy {
namespace Quic {

// TODO(danzh): when implement ProofSource, examine of it's necessary to
// differentiate server and client side context config.
class QuicServerTransportSocketFactory : public Network::DownstreamTransportSocketFactory,
                                         public QuicTransportSocketFactoryBase {
public:
  static absl::StatusOr<std::unique_ptr<QuicServerTransportSocketFactory>>
  create(bool enable_early_data, bool enable_resumption, Stats::Scope& store,
         Ssl::ServerContextConfigPtr config, Envoy::Ssl::ContextManager& manager,
         bool enable_ja3_fingerprinting = false, bool enable_ja4_fingerprinting = false);
  ~QuicServerTransportSocketFactory() override;

  // Network::DownstreamTransportSocketFactory
  Network::TransportSocketPtr createDownstreamTransportSocket() const override {
    PANIC("not implemented");
  }
  bool implementsSecureTransport() const override { return true; }

  void initialize() override;

  // The certificate and private key for a server name.
  struct CertificateAndKey {
    quiche::QuicheReferenceCountedPointer<quic::ProofSource::Chain> cert_;
    std::shared_ptr<quic::CertificatePrivateKey> private_key_;
  };

  // Returns the certificate and private key for `sni`. `cert_matched_sni` may be null. If
  // `count_selection`, also increments the ssl.certificate.<cert_name>.selected counter of the
  // certificate. The counter belongs to the server context, so it is incremented here, while the
  // context is held.
  CertificateAndKey getTlsCertificateAndKey(absl::string_view sni, bool* cert_matched_sni,
                                            bool count_selection) const;

  bool earlyDataEnabled() const { return enable_early_data_; }
  bool resumptionEnabled() const { return enable_resumption_; }
  bool ja3FingerprintingEnabled() const { return enable_ja3_fingerprinting_; }
  bool ja4FingerprintingEnabled() const { return enable_ja4_fingerprinting_; }

  struct SessionTicketConfig {
    // True when session ticket encryption keys are explicitly configured via
    // session_ticket_keys or session_ticket_keys_sds_secret_config. Without
    // keys, the server cannot encrypt or decrypt session tickets.
    bool has_keys;
    // True when disable_stateless_session_resumption is set in
    // DownstreamTlsContext. When enabled, the server will not issue session
    // tickets and clients must perform full handshakes on every connection.
    bool disable_stateless_resumption;
    // True when an external mechanism (e.g., SDS provider) manages session
    // resumption including ticket encryption/decryption. When set, Envoy
    // should not install its own session ticket key processing callback.
    bool handles_session_resumption;
  };

  SessionTicketConfig getSessionTicketConfig() const {
    return {!config_->sessionTicketKeys().empty(), config_->disableStatelessSessionResumption(),
            config_->capabilities().handles_session_resumption};
  }

  // Returns the current ServerContextImpl, pinning a shared_ptr so it
  // remains valid for the caller's lifetime. May return null before
  // initialize() completes or if context creation failed.
  Ssl::ServerContextSharedPtr sslCtx() const {
    absl::ReaderMutexLock l(ssl_ctx_mu_);
    return ssl_ctx_;
  }

  bool requiresClientCertificate() const { return config_->requireClientCertificate(); }

  const envoy::extensions::transport_sockets::tls::v3::CertificateCompression&
  certificateCompression() const {
    return config_->certificateCompression();
  }

  // True when a validation context is configured, independent of `requiresClientCertificate()`.
  bool clientCertificateValidationConfigured() const {
    return config_->validationContextConfigured();
  }

  // Applies the filter chain's key-exchange groups and compliance policy to a connection. On
  // failure the connection's handshake fails.
  absl::Status applyTlsParams(SSL* ssl) const;

protected:
  QuicServerTransportSocketFactory(bool enable_early_data, bool enable_resumption,
                                   Stats::Scope& store, Ssl::ServerContextConfigPtr config,
                                   Envoy::Ssl::ContextManager& manager,
                                   bool enable_ja3_fingerprinting, bool enable_ja4_fingerprinting,
                                   absl::Status& creation_status);

  absl::Status onSecretUpdated() override;

private:
  absl::StatusOr<Envoy::Ssl::ServerContextSharedPtr> createSslServerContext() const;

  Envoy::Ssl::ContextManager& manager_;
  Stats::Scope& stats_scope_;
  Ssl::ServerContextConfigPtr config_;
  const Ssl::TlsParams tls_params_;
  mutable absl::Mutex ssl_ctx_mu_;
  Envoy::Ssl::ServerContextSharedPtr ssl_ctx_ ABSL_GUARDED_BY(ssl_ctx_mu_);
  bool enable_early_data_;
  bool enable_resumption_;
  const bool enable_ja3_fingerprinting_;
  const bool enable_ja4_fingerprinting_;
};

class QuicServerTransportSocketConfigFactory
    : public QuicTransportSocketConfigFactory,
      public Server::Configuration::DownstreamTransportSocketConfigFactory {
public:
  // Server::Configuration::DownstreamTransportSocketConfigFactory
  absl::StatusOr<Network::DownstreamTransportSocketFactoryPtr>
  createTransportSocketFactory(const Protobuf::Message& config,
                               Server::Configuration::TransportSocketFactoryContext& context,
                               const std::vector<std::string>& server_names) override;

  // Server::Configuration::TransportSocketConfigFactory
  ProtobufTypes::MessagePtr createEmptyConfigProto() override;
};

DECLARE_FACTORY(QuicServerTransportSocketConfigFactory);

} // namespace Quic
} // namespace Envoy
