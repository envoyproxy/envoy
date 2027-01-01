#include "source/common/quic/quic_server_transport_socket_factory.h"

#include <memory>

#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.validate.h"
#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"

#include "source/common/quic/envoy_quic_utils.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_context_impl.h"
#include "source/common/tls/utility.h"

namespace Envoy {
namespace Quic {

absl::StatusOr<Network::DownstreamTransportSocketFactoryPtr>
QuicServerTransportSocketConfigFactory::createTransportSocketFactory(
    const Protobuf::Message& config, Server::Configuration::TransportSocketFactoryContext& context,
    const std::vector<std::string>& server_names) {
  auto& quic_transport = MessageUtil::downcastAndValidate<
      const envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport&>(
      config, context.messageValidationVisitor());

  absl::StatusOr<std::unique_ptr<Extensions::TransportSockets::Tls::ServerContextConfigImpl>>
      server_config_or_error = Extensions::TransportSockets::Tls::ServerContextConfigImpl::create(
          quic_transport.downstream_tls_context(), context, server_names, true);
  RETURN_IF_NOT_OK(server_config_or_error.status());
  auto server_config = std::move(server_config_or_error.value());
  // Requiring a client certificate is gated by a runtime guard, and needs a validation context to
  // validate the presented chain against.
  if (server_config->requireClientCertificate()) {
    if (!Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_mtls_server_enabled")) {
      return absl::InvalidArgumentError("TLS Client Authentication is not supported over QUIC");
    }

    // Only the presence of a validation context can be checked here, because its contents may come
    // from SDS and are not resolved yet. createSslServerContext() checks the trusted_ca once they
    // are.
    if (!server_config->validationContextConfigured()) {
      return absl::InvalidArgumentError(
          "QUIC downstream TLS context sets require_client_certificate but configures no "
          "validation context.");
    }
  }

  // QUIC does not re-validate the client certificate on session resumption. A resumed connection
  // reuses the verdict of the original handshake until the ticket expires. Resumption and early
  // data therefore default to off on filter chains that validate a client certificate. Operators
  // can still opt into resumption explicitly.
  const bool default_resumption =
      !(server_config->validationContextConfigured() &&
        Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.quic_mtls_resumption_disabled_by_default"));
  const bool enable_early_data =
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(quic_transport, enable_early_data, default_resumption);
  const bool enable_resumption =
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(quic_transport, enable_resumption, default_resumption);

  if (!enable_resumption && enable_early_data) {
    return absl::InvalidArgumentError(
        "QUIC early data is enabled but resumption is disabled. Early data requires resumption.");
  }

  auto factory_or_error = QuicServerTransportSocketFactory::create(
      enable_early_data, enable_resumption, context.statsScope(), std::move(server_config),
      context.serverFactoryContext().sslContextManager(),
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(quic_transport, enable_ja3_fingerprinting, false),
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(quic_transport, enable_ja4_fingerprinting, false));
  RETURN_IF_NOT_OK(factory_or_error.status());
  (*factory_or_error)->initialize();
  return std::move(*factory_or_error);
}

namespace {

bool canValidateClientCertificate(const Envoy::Ssl::ServerContextConfig& config) {
  if (!config.validationContextConfigured()) {
    return false;
  }

  const auto* validation_ctx = config.certificateValidationContext();
  if (validation_ctx == nullptr) {
    // The validation context is configured but not yet ready (pending SDS). Ignore this special
    // case and assume that it will eventually be ready.
    return true;
  }

  return !validation_ctx->caCert().empty() || validation_ctx->customValidatorConfig().has_value() ||
         validation_ctx->trustChainVerification() ==
             envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext::
                 ACCEPT_UNTRUSTED;
}

absl::Status initializeQuicCertAndKey(Ssl::TlsContext& context,
                                      const Ssl::TlsCertificateConfig& /*cert_config*/) {
  // Convert the certificate chain loaded into the context into PEM, as that is what the QUICHE
  // API expects. By using the version already loaded, instead of loading it from the source,
  // we can reuse all the code that loads from different formats, allows using passwords on the key,
  // etc.
  std::vector<std::string> chain;
  auto process_one_cert = [&](X509* cert) {
    bssl::UniquePtr<BIO> bio(BIO_new(BIO_s_mem()));
    int result = PEM_write_bio_X509(bio.get(), cert);
    ASSERT(result == 1);
    BUF_MEM* buf_mem = nullptr;
    result = BIO_get_mem_ptr(bio.get(), &buf_mem);
    std::string cert_str(buf_mem->data, buf_mem->length);
    std::istringstream pem_stream(cert_str);
    auto pem_result = quic::ReadNextPemMessage(&pem_stream);
    if (pem_result.status != quic::PemReadResult::Status::kOk) {
      return absl::InvalidArgumentError(
          "Error loading certificate in QUIC context: error from ReadNextPemMessage");
    }
    chain.push_back(std::move(pem_result.contents));
    return absl::OkStatus();
  };

  RETURN_IF_NOT_OK(process_one_cert(SSL_CTX_get0_certificate(context.ssl_ctx_.get())));

  STACK_OF(X509)* chain_stack = nullptr;
  int result = SSL_CTX_get0_chain_certs(context.ssl_ctx_.get(), &chain_stack);
  ASSERT(result == 1);
  for (size_t i = 0; i < sk_X509_num(chain_stack); i++) {
    RETURN_IF_NOT_OK(process_one_cert(sk_X509_value(chain_stack, i)));
  }

  quiche::QuicheReferenceCountedPointer<quic::ProofSource::Chain> cert_chain(
      new quic::ProofSource::Chain(chain));

  std::string error_details;
  bssl::UniquePtr<EVP_PKEY> pub_key(X509_get_pubkey(context.cert_chain_.get()));
  int sign_alg = deduceSignatureAlgorithmFromPublicKey(pub_key.get(), &error_details);
  if (sign_alg == 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to deduce signature algorithm from public key: ", error_details));
  }

  context.quic_cert_ = std::move(cert_chain);

  bssl::UniquePtr<EVP_PKEY> privateKey(
      bssl::UpRef(SSL_CTX_get0_privatekey(context.ssl_ctx_.get())));
  std::unique_ptr<quic::CertificatePrivateKey> pem_key =
      std::make_unique<quic::CertificatePrivateKey>(std::move(privateKey));
  if (pem_key == nullptr) {
    return absl::InvalidArgumentError("Failed to load QUIC private key.");
  }

  context.quic_private_key_ = std::move(pem_key);
  return absl::OkStatus();
}
} // namespace

absl::StatusOr<std::unique_ptr<QuicServerTransportSocketFactory>>
QuicServerTransportSocketFactory::create(bool enable_early_data, bool enable_resumption,
                                         Stats::Scope& store, Ssl::ServerContextConfigPtr config,
                                         Envoy::Ssl::ContextManager& manager,
                                         bool enable_ja3_fingerprinting,
                                         bool enable_ja4_fingerprinting) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<QuicServerTransportSocketFactory>(new QuicServerTransportSocketFactory(
      enable_early_data, enable_resumption, store, std::move(config), manager,
      enable_ja3_fingerprinting, enable_ja4_fingerprinting, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

QuicServerTransportSocketFactory::QuicServerTransportSocketFactory(
    bool enable_early_data, bool enable_resumption, Stats::Scope& scope,
    Ssl::ServerContextConfigPtr config, Envoy::Ssl::ContextManager& manager,
    bool enable_ja3_fingerprinting, bool enable_ja4_fingerprinting, absl::Status& creation_status)
    : QuicTransportSocketFactoryBase(scope, "server"), manager_(manager), stats_scope_(scope),
      config_(std::move(config)), tls_params_{.ecdh_curves = config_->ecdhCurves(),
                                              .compliance_policy = config_->compliancePolicy()},
      enable_early_data_(enable_early_data), enable_resumption_(enable_resumption),
      enable_ja3_fingerprinting_(enable_ja3_fingerprinting),
      enable_ja4_fingerprinting_(enable_ja4_fingerprinting) {
  auto ctx_or_error = createSslServerContext();
  SET_AND_RETURN_IF_NOT_OK(ctx_or_error.status(), creation_status);
  ssl_ctx_ = *ctx_or_error;
}

QuicServerTransportSocketFactory::~QuicServerTransportSocketFactory() {
  manager_.removeContext(ssl_ctx_);
}

absl::Status QuicServerTransportSocketFactory::applyTlsParams(SSL* ssl) const {
  return Extensions::TransportSockets::Tls::Utility::applyTlsParamsToSslOrFailHandshake(
      tls_params_, config_->capabilities().provides_ciphers_and_curves,
      config_->capabilities().provides_sigalgs, ssl);
}

absl::StatusOr<Envoy::Ssl::ServerContextSharedPtr>
QuicServerTransportSocketFactory::createSslServerContext() const {
  if (config_->requireClientCertificate()) {
    if (!canValidateClientCertificate(*config_)) {
      return absl::InvalidArgumentError(
          "QUIC downstream TLS context sets require_client_certificate but its validation context "
          "has no trusted_ca and no custom_validator_config, so no client certificate could be "
          "validated.");
    }
  }

  auto context_or_error =
      manager_.createSslServerContext(stats_scope_, *config_, initializeQuicCertAndKey);
  RETURN_IF_NOT_OK(context_or_error.status());
  return *context_or_error;
}

ProtobufTypes::MessagePtr QuicServerTransportSocketConfigFactory::createEmptyConfigProto() {
  return std::make_unique<
      envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>();
}

void QuicServerTransportSocketFactory::initialize() {
  config_->setSecretUpdateCallback([this]() {
    // The callback also updates config_ with the new secret.
    return onSecretUpdated();
  });
  if (!config_->alpnProtocols().empty()) {
    supported_alpns_ = absl::StrSplit(config_->alpnProtocols(), ',');
  }
}

QuicServerTransportSocketFactory::CertificateAndKey
QuicServerTransportSocketFactory::getTlsCertificateAndKey(absl::string_view sni,
                                                          bool* cert_matched_sni,
                                                          bool count_selection) const {
  // onSecretUpdated() could be invoked in the middle of checking the existence of , and using,
  // ssl_ctx. Capture ssl_ctx_ into a local variable so that we check and use the same ssl_ctx.
  Envoy::Ssl::ServerContextSharedPtr ssl_ctx;
  {
    absl::ReaderMutexLock l(ssl_ctx_mu_);
    ssl_ctx = ssl_ctx_;
  }
  if (!ssl_ctx) {
    ENVOY_LOG(warn, "SDS hasn't finished updating Ssl context config yet.");
    stats_.downstream_context_secrets_not_ready_.inc();
    if (cert_matched_sni != nullptr) {
      *cert_matched_sni = false;
    }
    return {};
  }
  auto ctx =
      std::dynamic_pointer_cast<Extensions::TransportSockets::Tls::ServerContextImpl>(ssl_ctx);
  const Ssl::CurveNIDVector supported_curves =
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_support_additional_ecdsa_curves")
          ? Ssl::CurveNIDVector{NID_X9_62_prime256v1, NID_secp384r1, NID_secp521r1}
          : Ssl::CurveNIDVector{NID_X9_62_prime256v1};
  auto [tls_context, ocsp_staple_action] =
      ctx->findTlsContext(sni, supported_curves, false /* TODO: ocsp_capable */, cert_matched_sni);
  // The counter is in the certificate stats scope of the context, which ``ssl_ctx`` keeps alive.
  if (count_selection && tls_context.selected_counter_ != nullptr) {
    tls_context.selected_counter_->inc();
  }

  // Thread safety note: accessing the tls_context requires holding a shared_ptr to the ``ssl_ctx``.
  // Both of these members are themselves reference counted, so it is safe to use them after
  // ``ssl_ctx`` goes out of scope after the function returns.
  return {tls_context.quic_cert_, tls_context.quic_private_key_};
}

absl::Status QuicServerTransportSocketFactory::onSecretUpdated() {
  ENVOY_LOG(debug, "Secret is updated.");

  auto ctx_or_error = createSslServerContext();
  RETURN_IF_NOT_OK(ctx_or_error.status());
  {
    absl::WriterMutexLock l(ssl_ctx_mu_);
    std::swap(*ctx_or_error, ssl_ctx_);
  }
  manager_.removeContext(*ctx_or_error);

  stats_.context_config_update_by_sds_.inc();
  return absl::OkStatus();
}

REGISTER_FACTORY(QuicServerTransportSocketConfigFactory,
                 Server::Configuration::DownstreamTransportSocketConfigFactory);

} // namespace Quic
} // namespace Envoy
