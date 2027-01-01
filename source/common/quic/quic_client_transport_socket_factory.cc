#include "source/common/quic/quic_client_transport_socket_factory.h"

#include <memory>

#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.validate.h"

#include "source/common/common/assert.h"
#include "source/common/quic/envoy_quic_proof_verifier.h"
#include "source/common/quic/envoy_quic_utils.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/cert_compression.h"
#include "source/common/tls/context_config_impl.h"
#include "source/common/tls/context_impl.h"
#include "source/common/tls/utility.h"

#include "absl/strings/str_cat.h"
#include "quiche/quic/core/crypto/quic_client_session_cache.h"

namespace Envoy {
namespace Quic {

namespace {

// The QUICHE client handshaker requires direct access to the private key, so client certificates
// configured with a private key provider cannot be supported on QUIC.
absl::Status validateClientCertificatesForQuic(const Ssl::ClientContextConfig& config) {
  for (const auto& tls_certificate : config.tlsCertificates()) {
    if (tls_certificate.get().privateKeyMethod() != nullptr) {
      return absl::UnimplementedError(
          "client certificates with a private key provider are not supported on QUIC");
    }
  }
  return absl::OkStatus();
}

// Returns true if the server certificate is validated against a trusted CA but nothing checks its
// identity: no SAN matchers, certificate pins or custom validator, and no
// ``auto_sni_san_validation``. HTTP/3 used to check such certificates against the SNI anyway; the
// TLS client on TCP does not.
bool reliesOnImplicitHostnameCheck(const Ssl::CertificateValidationContextConfig& config) {
  return !config.caCert().empty() &&
         config.trustChainVerification() != envoy::extensions::transport_sockets::tls::v3::
                                                CertificateValidationContext::ACCEPT_UNTRUSTED &&
         !config.autoSniSanMatch() && config.subjectAltNameMatchers().empty() &&
         config.verifyCertificateHashList().empty() && config.verifyCertificateSpkiList().empty() &&
         !config.customValidatorConfig().has_value();
}

// Installs the configured client certificate chain and private key on the QUICHE client SSL
// context so that upstream QUIC connections present a certificate when the peer requests one.
// The QUICHE SSL context uses the CRYPTO_BUFFER-based method, so the chain is installed via
// SSL_CTX_set_chain_and_key rather than the X509-based APIs.
absl::Status configureQuicClientCertChain(SSL_CTX* quic_ssl_ctx,
                                          const Ssl::TlsContext& tls_context) {
  if (tls_context.cert_chain_ == nullptr) {
    // No client certificate configured.
    return absl::OkStatus();
  }
  EVP_PKEY* private_key = SSL_CTX_get0_privatekey(tls_context.ssl_ctx_.get());
  if (private_key == nullptr) {
    // The private key is not directly accessible when a private key provider is configured.
    // Configurations with a provider are rejected at config load time and on SDS updates, so
    // reaching this is a bug (reported by the caller).
    return absl::UnimplementedError(
        "client certificates with a private key provider are not supported on QUIC");
  }

  std::vector<bssl::UniquePtr<CRYPTO_BUFFER>> chain;
  auto append_cert = [&chain](X509* cert) {
    uint8_t* der = nullptr;
    const int len = i2d_X509(cert, &der);
    if (len <= 0) {
      return false;
    }
    bssl::UniquePtr<uint8_t> free_der(der);
    chain.emplace_back(CRYPTO_BUFFER_new(der, len, nullptr));
    return chain.back() != nullptr;
  };
  if (!append_cert(tls_context.cert_chain_.get())) {
    return absl::InvalidArgumentError("failed to convert client certificate for QUIC");
  }
  STACK_OF(X509)* intermediates = nullptr;
  SSL_CTX_get0_chain_certs(tls_context.ssl_ctx_.get(), &intermediates);
  for (size_t i = 0; intermediates != nullptr && i < sk_X509_num(intermediates); i++) {
    if (!append_cert(sk_X509_value(intermediates, i))) {
      return absl::InvalidArgumentError("failed to convert client certificate chain for QUIC");
    }
  }

  std::vector<CRYPTO_BUFFER*> raw_chain;
  raw_chain.reserve(chain.size());
  for (const auto& cert : chain) {
    raw_chain.push_back(cert.get());
  }
  if (SSL_CTX_set_chain_and_key(quic_ssl_ctx, raw_chain.data(), raw_chain.size(), private_key,
                                nullptr) != 1) {
    return absl::InternalError("failed to install client certificate chain for QUIC");
  }
  return absl::OkStatus();
}

// Applies the configured key exchange groups, signature algorithms and compliance policy to the
// QUICHE client config, which otherwise uses the TLS library's defaults. Cipher suites and protocol
// versions are skipped, since QUIC is TLS 1.3 only.
absl::Status applyTlsParamsForQuic(const Ssl::ClientContextConfig& config,
                                   quic::QuicCryptoClientConfig& crypto_config) {
  using Extensions::TransportSockets::Tls::Utility::compliancePolicyToSslPolicy;
  using Extensions::TransportSockets::Tls::Utility::validateCipherCurveAndSigalgsOnSslCtx;

  const Ssl::HandshakerCapabilities capabilities = config.capabilities();
  RETURN_IF_NOT_OK(validateCipherCurveAndSigalgsOnSslCtx(
      /*cipher_suites=*/"",
      capabilities.provides_ciphers_and_curves ? absl::string_view() : config.ecdhCurves(),
      capabilities.provides_sigalgs ? absl::string_view() : config.signatureAlgorithms(),
      crypto_config.ssl_ctx()));
  if (const auto policy = config.compliancePolicy(); policy.has_value()) {
    const auto ssl_policy_or_error = compliancePolicyToSslPolicy(*policy);
    RETURN_IF_NOT_OK(ssl_policy_or_error.status());
    // QUICHE applies the policy to each connection last, as it overrides the settings above.
    crypto_config.set_ssl_compliance_policy(*ssl_policy_or_error);
  }
  return absl::OkStatus();
}

} // namespace

absl::StatusOr<std::unique_ptr<QuicClientTransportSocketFactory>>
QuicClientTransportSocketFactory::create(
    Ssl::ClientContextConfigPtr config,
    Server::Configuration::TransportSocketFactoryContext& context) {
  if (config->tlsCertificateSelectorFactory()) {
    return absl::UnimplementedError("Client certificate selector not supported on QUIC");
  }
  absl::Status creation_status = absl::OkStatus();
  auto factory = std::unique_ptr<QuicClientTransportSocketFactory>(
      new QuicClientTransportSocketFactory(std::move(config), context, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  if (factory->client_certificates_enabled_) {
    // Reject incompatible client certificates at config load time.
    RETURN_IF_NOT_OK(validateClientCertificatesForQuic(*factory->clientContextConfig()));
  }
  const Ssl::CertificateValidationContextConfig* validation_context =
      factory->clientContextConfig()->certificateValidationContext();
  if (validation_context != nullptr && reliesOnImplicitHostnameCheck(*validation_context) &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_upstream_hostname_check_matches_tcp")) {
    ENVOY_LOG(warn,
              "HTTP/3 upstream TLS context validates the server certificate against a trusted CA "
              "but has no identity check. Like TLS over TCP, HTTP/3 no longer requires the "
              "certificate to match the SNI. Set auto_sni_san_validation or "
              "match_typed_subject_alt_names to check the server identity, or set the runtime "
              "guard envoy.reloadable_features.quic_upstream_hostname_check_matches_tcp to false "
              "to restore the previous behavior.");
  }
  factory->initialize();
  return factory;
}

absl::StatusOr<Network::UpstreamTransportSocketFactoryPtr>
QuicClientTransportSocketConfigFactory::createTransportSocketFactory(
    const Protobuf::Message& config,
    Server::Configuration::TransportSocketFactoryContext& context) {
  auto quic_transport = MessageUtil::downcastAndValidate<
      const envoy::extensions::transport_sockets::quic::v3::QuicUpstreamTransport&>(
      config, context.messageValidationVisitor());
  absl::StatusOr<std::unique_ptr<Extensions::TransportSockets::Tls::ClientContextConfigImpl>>
      client_config_or_error = Extensions::TransportSockets::Tls::ClientContextConfigImpl::create(
          quic_transport.upstream_tls_context(), context);
  RETURN_IF_NOT_OK(client_config_or_error.status());
  return QuicClientTransportSocketFactory::create(std::move(*client_config_or_error), context);
}

QuicClientTransportSocketFactory::QuicClientTransportSocketFactory(
    Ssl::ClientContextConfigPtr config,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    absl::Status& creation_status)
    : QuicTransportSocketFactoryBase(factory_context.statsScope(), "client"),
      tls_slot_(factory_context.serverFactoryContext().threadLocal()),
      client_certificates_enabled_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_upstream_client_certificates")),
      apply_tls_settings_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_upstream_apply_tls_settings")) {
  auto factory_or_error = Extensions::TransportSockets::Tls::ClientSslSocketFactory::create(
      std::move(config), factory_context.serverFactoryContext().sslContextManager(),
      factory_context.statsScope());
  SET_AND_RETURN_IF_NOT_OK(factory_or_error.status(), creation_status);
  fallback_factory_ = std::move(*factory_or_error);
  // Reject SDS updates that deliver a certificate incompatible with QUIC so the update is
  // surfaced as a config rejection with the usual observability signals, instead of connections
  // failing later. Static configurations are rejected in create(); a failure in getCryptoConfig()
  // after these checks is an ENVOY_BUG.
  fallback_factory_->setSecretUpdateValidationHook([this]() -> absl::Status {
    if (!client_certificates_enabled_) {
      return absl::OkStatus();
    }
    return validateClientCertificatesForQuic(*clientContextConfig());
  });
  tls_slot_.set([](Event::Dispatcher&) { return std::make_shared<ThreadLocalQuicConfig>(); });
}

void QuicClientTransportSocketFactory::initialize() {
  if (!fallback_factory_->clientContextConfig()->alpnProtocols().empty()) {
    supported_alpns_ =
        absl::StrSplit(fallback_factory_->clientContextConfig()->alpnProtocols(), ',');
  }
}

ProtobufTypes::MessagePtr QuicClientTransportSocketConfigFactory::createEmptyConfigProto() {
  return std::make_unique<envoy::extensions::transport_sockets::quic::v3::QuicUpstreamTransport>();
}

std::shared_ptr<quic::QuicCryptoClientConfig> QuicClientTransportSocketFactory::getCryptoConfig() {
  Envoy::Ssl::ClientContextSharedPtr context = sslCtx();
  // If the secrets haven't been loaded, there is no crypto config.
  if (context == nullptr) {
    ENVOY_LOG(warn, "SDS hasn't finished updating Ssl context config yet.");
    stats_.upstream_context_secrets_not_ready_.inc();
    return nullptr;
  }

  ASSERT(tls_slot_.currentThreadRegistered());
  ThreadLocalQuicConfig& tls_config = *tls_slot_;

  if (tls_config.client_context_ != context) {
    bool accept_untrusted =
        clientContextConfig() && clientContextConfig()->certificateValidationContext() &&
        clientContextConfig()->certificateValidationContext()->trustChainVerification() ==
            envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext::
                ACCEPT_UNTRUSTED;
    // Without a session cache, QUICHE does not resume sessions.
    std::unique_ptr<quic::QuicClientSessionCache> session_cache;
    if (!apply_tls_settings_ || clientContextConfig()->maxSessionKeys() > 0) {
      session_cache = std::make_unique<quic::QuicClientSessionCache>();
    }
    // If the context has been updated, update the crypto config.
    tls_config.client_context_ = context;
    tls_config.crypto_config_ = std::make_shared<quic::QuicCryptoClientConfig>(
        std::make_unique<Quic::EnvoyQuicProofVerifier>(std::move(context), accept_untrusted),
        std::move(session_cache));

    if (apply_tls_settings_) {
      absl::Status status =
          applyTlsParamsForQuic(*clientContextConfig(), *tls_config.crypto_config_);
      if (!status.ok()) {
        // The TLS context for TCP has validated the same settings, so a failure here means a bug.
        // Fail closed rather than connecting with the TLS library's defaults.
        IS_ENVOY_BUG(absl::StrCat("Failed to apply TLS parameters for QUIC: ", status.message()));
        tls_config.client_context_ = nullptr;
        tls_config.crypto_config_ = nullptr;
        return nullptr;
      }
    }

    using Extensions::TransportSockets::Tls::CertCompression;
    CertCompression::registerAlgorithms(
        tls_config.crypto_config_->ssl_ctx(), CertCompression::Mode::Decompress,
        CertCompression::enabledAlgorithms(clientContextConfig()->certificateCompression(),
                                           /*quic=*/true));

    if (client_certificates_enabled_) {
      absl::Status status = configureQuicClientCertChain(
          tls_config.crypto_config_->ssl_ctx(), tls_config.client_context_->getTlsContext());
      if (!status.ok()) {
        // Incompatible configurations are rejected at config load time and incompatible SDS
        // updates are rejected by the secret update validation hook, both using the same latched
        // runtime flag value, so a failure here means a bug. Fail closed rather than sending
        // connections without the configured client certificate.
        IS_ENVOY_BUG(absl::StrCat("Failed to install client certificate chain for QUIC: ",
                                  status.message()));
        tls_config.client_context_ = nullptr;
        tls_config.crypto_config_ = nullptr;
        return nullptr;
      }
    }
  }
  // Return the latest crypto config.
  return tls_config.crypto_config_;
}

REGISTER_FACTORY(QuicClientTransportSocketConfigFactory,
                 Server::Configuration::UpstreamTransportSocketConfigFactory);

} // namespace Quic
} // namespace Envoy
