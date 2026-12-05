#include "source/common/tls/context_config_impl.h"

#include <memory>
#include <string>

#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/empty_string.h"
#include "source/common/config/datasource.h"
#include "source/common/crypto/utility.h"
#include "source/common/network/cidr_range.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/secret/sds_api.h"
#include "source/common/shared_pool/shared_pool.h"
#include "source/common/ssl/certificate_validation_context_config_impl.h"
#include "source/common/tls/ssl_handshaker.h"

#include "openssl/crypto.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

SINGLETON_MANAGER_REGISTRATION(cipher_suites_pool);

namespace {

std::string generateCertificateHash(absl::string_view cert_data) {
  // Calculate SHA-256 hash of cert data and take first 8 chars
  auto hash =
      Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(cert_data));

  return hash.substr(0, 8);
}

// Returns what identifies the certificate that a data source loads: the path of a file, the name
// of an environment variable, or the inline data. A file or an environment variable keeps its
// identity when the certificate it holds is rotated.
absl::string_view dataSourceIdentity(const envoy::config::core::v3::DataSource& source) {
  switch (source.specifier_case()) {
  case envoy::config::core::v3::DataSource::SpecifierCase::kFilename:
    return source.filename();
  case envoy::config::core::v3::DataSource::SpecifierCase::kInlineBytes:
    return source.inline_bytes();
  case envoy::config::core::v3::DataSource::SpecifierCase::kInlineString:
    return source.inline_string();
  case envoy::config::core::v3::DataSource::SpecifierCase::kEnvironmentVariable:
    return source.environment_variable();
  case envoy::config::core::v3::DataSource::SpecifierCase::SPECIFIER_NOT_SET:
    return {};
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

// Returns the name of a TLS certificate that is configured inline rather than as an SDS secret.
// The name keys the per-certificate stats, so the certificates of a context must get distinct
// names.
std::string unnamedCertificateName(
    const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& tls_certificate) {
  std::string cert_id = "unnamed_cert_";
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_distinct_unnamed_certificate_names")) {
    // Only inline_bytes contributes, so certificates loaded from a file, an inline string or an
    // environment variable all get the same name.
    if (tls_certificate.has_certificate_chain()) {
      absl::StrAppend(&cert_id,
                      generateCertificateHash(tls_certificate.certificate_chain().inline_bytes()));
    }
    return cert_id;
  }
  if (tls_certificate.has_certificate_chain()) {
    absl::StrAppend(
        &cert_id, generateCertificateHash(dataSourceIdentity(tls_certificate.certificate_chain())));
  } else if (tls_certificate.has_pkcs12()) {
    absl::StrAppend(&cert_id,
                    generateCertificateHash(dataSourceIdentity(tls_certificate.pkcs12())));
  }
  return cert_id;
}

std::vector<TlsCertificateConfigProviderSharedPtrWithName> getTlsCertificateConfigProviders(
    const envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    absl::Status& creation_status) {
  std::vector<TlsCertificateConfigProviderSharedPtrWithName> providers;
  if (!config.tls_certificates().empty()) {
    for (const auto& tls_certificate : config.tls_certificates()) {
      if (!tls_certificate.has_private_key_provider() && !tls_certificate.has_certificate_chain() &&
          !tls_certificate.has_private_key() && !tls_certificate.has_pkcs12()) {
        continue;
      }

      providers.push_back(TlsCertificateConfigProviderSharedPtrWithName{
          unnamedCertificateName(tls_certificate),
          factory_context.serverFactoryContext().secretManager().createInlineTlsCertificateProvider(
              tls_certificate)});
    }
    return providers;
  }
  if (!config.tls_certificate_sds_secret_configs().empty()) {
    for (const auto& sds_secret_config : config.tls_certificate_sds_secret_configs()) {
      if (sds_secret_config.has_sds_config()) {
        // Fetch dynamic secret.
        providers.push_back(TlsCertificateConfigProviderSharedPtrWithName{
            sds_secret_config.name(),
            factory_context.serverFactoryContext()
                .secretManager()
                .findOrCreateTlsCertificateProvider(
                    sds_secret_config.sds_config(), sds_secret_config.name(),
                    factory_context.serverFactoryContext(), factory_context.initManager(), true)});
      } else {
        // Load static secret.
        auto secret_provider =
            factory_context.serverFactoryContext().secretManager().findStaticTlsCertificateProvider(
                sds_secret_config.name());
        if (!secret_provider) {
          creation_status = absl::InvalidArgumentError(
              fmt::format("Unknown static secret: {}", sds_secret_config.name()));
          return {};
        }
        providers.push_back(TlsCertificateConfigProviderSharedPtrWithName{sds_secret_config.name(),
                                                                          secret_provider});
      }
    }
    return providers;
  }
  return {};
}

Secret::CertificateValidationContextConfigProviderSharedPtr getProviderFromSds(
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    const envoy::extensions::transport_sockets::tls::v3::SdsSecretConfig& sds_secret_config,
    absl::Status& creation_status) {
  if (sds_secret_config.has_sds_config()) {
    // Fetch dynamic secret.
    return factory_context.serverFactoryContext()
        .secretManager()
        .findOrCreateCertificateValidationContextProvider(
            sds_secret_config.sds_config(), sds_secret_config.name(),
            factory_context.serverFactoryContext(), factory_context.initManager());
  } else {
    // Load static secret.
    auto secret_provider =
        factory_context.serverFactoryContext()
            .secretManager()
            .findStaticCertificateValidationContextProvider(sds_secret_config.name());
    if (secret_provider) {
      return secret_provider;
    }
    creation_status = absl::InvalidArgumentError(
        fmt::format("Unknown static certificate validation context: {}", sds_secret_config.name()));
  }
  return nullptr;
}

CertificateValidationContextConfigProviderSharedPtrWithName
getCertificateValidationContextConfigProvider(
    const envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    std::unique_ptr<envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext>*
        default_cvc,
    absl::Status& creation_status) {
  switch (config.validation_context_type_case()) {
  case envoy::extensions::transport_sockets::tls::v3::CommonTlsContext::ValidationContextTypeCase::
      kValidationContext: {
    std::string ca_cert_id = "unnamed_ca_cert";
    const auto& validation_context = config.validation_context();
    if (validation_context.has_trusted_ca()) {
      const std::string hash_id =
          generateCertificateHash(validation_context.trusted_ca().inline_bytes());
      if (!hash_id.empty()) {
        absl::StrAppend(&ca_cert_id, "_", hash_id);
      }
    }
    return CertificateValidationContextConfigProviderSharedPtrWithName{
        ca_cert_id,
        factory_context.serverFactoryContext()
            .secretManager()
            .createInlineCertificateValidationContextProvider(config.validation_context())};
  }
  case envoy::extensions::transport_sockets::tls::v3::CommonTlsContext::ValidationContextTypeCase::
      kValidationContextSdsSecretConfig: {
    const auto& sds_secret_config = config.validation_context_sds_secret_config();
    return CertificateValidationContextConfigProviderSharedPtrWithName{
        sds_secret_config.name(),
        getProviderFromSds(factory_context, sds_secret_config, creation_status)};
  }
  case envoy::extensions::transport_sockets::tls::v3::CommonTlsContext::ValidationContextTypeCase::
      kCombinedValidationContext: {
    *default_cvc = std::make_unique<
        envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext>(
        config.combined_validation_context().default_validation_context());
    const auto& sds_secret_config =
        config.combined_validation_context().validation_context_sds_secret_config();
    return CertificateValidationContextConfigProviderSharedPtrWithName{
        sds_secret_config.name(),
        getProviderFromSds(factory_context, sds_secret_config, creation_status)};
  }
  default:
    return {EMPTY_STRING, nullptr};
  }
}

std::shared_ptr<SharedPool::ObjectSharedPool<std::string>>
getCipherSuitesPool(Singleton::Manager& singleton_manager, Event::Dispatcher& dispatcher) {
  return singleton_manager.getTyped<SharedPool::ObjectSharedPool<std::string>>(
      SINGLETON_MANAGER_REGISTERED_NAME(cipher_suites_pool), [&dispatcher] {
        return std::make_shared<SharedPool::ObjectSharedPool<std::string>>(dispatcher);
      });
}

} // namespace

ContextConfigImpl::ContextConfigImpl(
    const envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& config,
    bool auto_sni_san_match, const unsigned default_min_protocol_version,
    const unsigned default_max_protocol_version, const std::string& default_cipher_suites,
    const std::string& default_curves,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    absl::Status& creation_status)
    : api_(factory_context.serverFactoryContext().api()),
      options_(factory_context.serverFactoryContext().options()),
      singleton_manager_(factory_context.serverFactoryContext().singletonManager()),
      lifecycle_notifier_(factory_context.serverFactoryContext().lifecycleNotifier()),
      auto_sni_san_match_(auto_sni_san_match),
      alpn_protocols_(RepeatedPtrUtil::join(config.alpn_protocols(), ",")),
      cipher_suites_(
          getCipherSuitesPool(factory_context.serverFactoryContext().singletonManager(),
                              factory_context.serverFactoryContext().mainThreadDispatcher())
              ->getObject(StringUtil::nonEmptyStringOrDefault(
                  RepeatedPtrUtil::join(config.tls_params().cipher_suites(), ":"),
                  default_cipher_suites))),
      ecdh_curves_(StringUtil::nonEmptyStringOrDefault(
          RepeatedPtrUtil::join(config.tls_params().ecdh_curves(), ":"), default_curves)),
      signature_algorithms_(RepeatedPtrUtil::join(config.tls_params().signature_algorithms(), ":")),
      tls_certificate_providers_(
          getTlsCertificateConfigProviders(config, factory_context, creation_status)),
      certificate_validation_context_provider_(getCertificateValidationContextConfigProvider(
          config, factory_context, &default_cvc_, creation_status)),
      min_protocol_version_(tlsVersionFromProto(config.tls_params().tls_minimum_protocol_version(),
                                                default_min_protocol_version)),
      max_protocol_version_(tlsVersionFromProto(config.tls_params().tls_maximum_protocol_version(),
                                                default_max_protocol_version)),
      max_send_fragment_(PROTOBUF_GET_OPTIONAL_WRAPPED(config, max_send_fragment)),
      factory_context_(factory_context), tls_keylog_path_(config.key_log().path()),
      compliance_policy_(Utility::compliancePolicyFromProto(config.tls_params())) {
  SET_AND_RETURN_IF_NOT_OK(creation_status, creation_status);
  auto list_or_error = Network::Address::IpList::create(config.key_log().local_address_range());
  SET_AND_RETURN_IF_NOT_OK(list_or_error.status(), creation_status);
  tls_keylog_local_ = std::move(list_or_error.value());
  list_or_error = Network::Address::IpList::create(config.key_log().remote_address_range());
  SET_AND_RETURN_IF_NOT_OK(list_or_error.status(), creation_status);
  tls_keylog_remote_ = std::move(list_or_error.value());

  if (certificate_validation_context_provider_.provider_ != nullptr) {
    if (default_cvc_) {
      // We need to validate combined certificate validation context.
      // The default certificate validation context and dynamic certificate validation
      // context could only contain partial fields, which is okay to fail the validation.
      // But the combined certificate validation context should pass validation. If
      // validation of combined certificate validation context fails,
      // getCombinedValidationContextConfig() throws exception, validation_context_config_ will not
      // get updated.
      cvc_validation_callback_handle_ =
          certificate_validation_context_provider_.provider_->addValidationCallback(
              [this](
                  const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext&
                      dynamic_cvc) {
                return getCombinedValidationContextConfig(
                           dynamic_cvc, certificate_validation_context_provider_.certificate_name_)
                    .status();
              });
    }
    // Load inlined, static or dynamic secret that's already available.
    if (certificate_validation_context_provider_.provider_->secret() != nullptr) {
      if (default_cvc_) {
        auto context_or_error = getCombinedValidationContextConfig(
            *certificate_validation_context_provider_.provider_->secret(),
            certificate_validation_context_provider_.certificate_name_);
        SET_AND_RETURN_IF_NOT_OK(context_or_error.status(), creation_status);
        validation_context_config_ = std::move(*context_or_error);
      } else {
        auto config_or_status = Envoy::Ssl::CertificateValidationContextConfigImpl::create(
            *certificate_validation_context_provider_.provider_->secret(), auto_sni_san_match, api_,
            certificate_validation_context_provider_.certificate_name_);
        SET_AND_RETURN_IF_NOT_OK(config_or_status.status(), creation_status);
        validation_context_config_ = std::move(config_or_status.value());
      }
    }
  }
  // Load inlined, static or dynamic secrets that are already available.
  if (!tls_certificate_providers_.empty()) {
    for (auto& provider : tls_certificate_providers_) {
      if (provider.provider_->secret() != nullptr) {
        auto config_or_error = Ssl::TlsCertificateConfigImpl::create(
            *provider.provider_->secret(), factory_context, api_, provider.certificate_name_);
        SET_AND_RETURN_IF_NOT_OK(config_or_error.status(), creation_status);
        tls_certificate_configs_.emplace_back(std::move(*config_or_error));
      }
    }
  }

  HandshakerFactoryContextImpl handshaker_factory_context(api_, options_, alpn_protocols_,
                                                          singleton_manager_, lifecycle_notifier_);
  Ssl::HandshakerFactory* handshaker_factory;
  if (config.has_custom_handshaker()) {
    // If a custom handshaker is configured, derive the factory from the config.
    const auto& handshaker_config = config.custom_handshaker();
    handshaker_factory =
        &Config::Utility::getAndCheckFactory<Ssl::HandshakerFactory>(handshaker_config);
    handshaker_factory_cb_ = handshaker_factory->createHandshakerCb(
        handshaker_config.typed_config(), handshaker_factory_context,
        factory_context.messageValidationVisitor());
  } else {
    // Otherwise, derive the config from the default factory.
    handshaker_factory = HandshakerFactoryImpl::getDefaultHandshakerFactory();
    handshaker_factory_cb_ = handshaker_factory->createHandshakerCb(
        *handshaker_factory->createEmptyConfigProto(), handshaker_factory_context,
        factory_context.messageValidationVisitor());
  }
  capabilities_ = handshaker_factory->capabilities();
  sslctx_cb_ = handshaker_factory->sslctxCb(handshaker_factory_context);
}

absl::StatusOr<Ssl::CertificateValidationContextConfigPtr>
ContextConfigImpl::getCombinedValidationContextConfig(
    const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& dynamic_cvc,
    const std::string& name) {
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext combined_cvc =
      *default_cvc_;
  combined_cvc.MergeFrom(dynamic_cvc);
  auto config_or_status = Envoy::Ssl::CertificateValidationContextConfigImpl::create(
      combined_cvc, auto_sni_san_match_, api_, name);
  RETURN_IF_NOT_OK(config_or_status.status());
  return std::move(config_or_status.value());
}

void ContextConfigImpl::setSecretUpdateCallback(std::function<absl::Status()> callback) {
  // When any of tls_certificate_providers_ receives a new secret, this callback updates
  // ContextConfigImpl::tls_certificate_configs_ with new secret.
  for (const auto& tls_certificate_provider : tls_certificate_providers_) {
    tc_update_callback_handles_.push_back(
        tls_certificate_provider.provider_->addUpdateCallback([this, callback]() {
          tls_certificate_configs_.clear();
          for (const auto& tls_certificate_provider : tls_certificate_providers_) {
            auto* secret = tls_certificate_provider.provider_->secret();
            if (secret != nullptr) {
              auto config_or_error = Ssl::TlsCertificateConfigImpl::create(
                  *secret, factory_context_, api_, tls_certificate_provider.certificate_name_);
              RETURN_IF_NOT_OK(config_or_error.status());
              tls_certificate_configs_.emplace_back(std::move(*config_or_error));
            }
          }
          return callback();
        }));
  }
  if (certificate_validation_context_provider_.provider_) {
    if (default_cvc_) {
      // Once certificate_validation_context_provider_ receives new secret, this callback updates
      // ContextConfigImpl::validation_context_config_ with a combined certificate validation
      // context. The combined certificate validation context is created by merging new secret
      // into default_cvc_.
      cvc_update_callback_handle_ =
          certificate_validation_context_provider_.provider_->addUpdateCallback([this, callback]() {
            auto context_or_error = getCombinedValidationContextConfig(
                *certificate_validation_context_provider_.provider_->secret(),
                certificate_validation_context_provider_.certificate_name_);
            RETURN_IF_NOT_OK(context_or_error.status());
            validation_context_config_ = std::move(*context_or_error);
            return callback();
          });
    } else {
      // Once certificate_validation_context_provider_ receives new secret, this callback updates
      // ContextConfigImpl::validation_context_config_ with new secret.
      cvc_update_callback_handle_ =
          certificate_validation_context_provider_.provider_->addUpdateCallback([this, callback]() {
            auto config_or_status = Envoy::Ssl::CertificateValidationContextConfigImpl::create(
                *certificate_validation_context_provider_.provider_->secret(), auto_sni_san_match_,
                api_, certificate_validation_context_provider_.certificate_name_);
            RETURN_IF_NOT_OK(config_or_status.status());
            validation_context_config_ = std::move(config_or_status.value());
            return callback();
          });
    }
  }
}

Ssl::HandshakerFactoryCb ContextConfigImpl::createHandshaker() const {
  return handshaker_factory_cb_;
}

unsigned ContextConfigImpl::tlsVersionFromProto(
    const envoy::extensions::transport_sockets::tls::v3::TlsParameters::TlsProtocol& version,
    unsigned default_version) {
  return Utility::tlsVersionFromProto(version, default_version);
}

const unsigned ClientContextConfigImpl::DEFAULT_MIN_VERSION = TLS1_2_VERSION;
const unsigned ClientContextConfigImpl::DEFAULT_MAX_VERSION = TLS1_3_VERSION;
const unsigned ClientContextConfigImpl::DEFAULT_MAX_VERSION_LEGACY = TLS1_2_VERSION;

const std::string ClientContextConfigImpl::DEFAULT_CIPHER_SUITES =
    "[ECDHE-ECDSA-AES128-GCM-SHA256|ECDHE-ECDSA-CHACHA20-POLY1305]:"
    "[ECDHE-RSA-AES128-GCM-SHA256|ECDHE-RSA-CHACHA20-POLY1305]:"
    "ECDHE-ECDSA-AES256-GCM-SHA384:"
    "ECDHE-RSA-AES256-GCM-SHA384:";

const std::string ClientContextConfigImpl::DEFAULT_CIPHER_SUITES_FIPS =
    "ECDHE-ECDSA-AES128-GCM-SHA256:"
    "ECDHE-RSA-AES128-GCM-SHA256:"
    "ECDHE-ECDSA-AES256-GCM-SHA384:"
    "ECDHE-RSA-AES256-GCM-SHA384:";

const std::string ClientContextConfigImpl::DEFAULT_CURVES = "X25519MLKEM768:"
                                                            "X25519:"
                                                            "P-256";

const std::string ClientContextConfigImpl::DEFAULT_CURVES_NO_PQC = "X25519:"
                                                                   "P-256";

const std::string ClientContextConfigImpl::DEFAULT_CURVES_FIPS = "X25519MLKEM768:"
                                                                 "P-256";

const std::string ClientContextConfigImpl::DEFAULT_CURVES_FIPS_NO_PQC = "P-256";

absl::StatusOr<std::unique_ptr<ClientContextConfigImpl>> ClientContextConfigImpl::create(
    const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& config,
    Server::Configuration::TransportSocketFactoryContext& secret_provider_context) {
  absl::Status creation_status = absl::OkStatus();
  std::unique_ptr<ClientContextConfigImpl> ret = absl::WrapUnique(
      new ClientContextConfigImpl(config, secret_provider_context, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

ClientContextConfigImpl::ClientContextConfigImpl(
    const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    absl::Status& creation_status)
    : ContextConfigImpl(
          config.common_tls_context(), config.auto_sni_san_validation(), DEFAULT_MIN_VERSION,
          Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.default_client_tls_max_version_is_1_3")
              ? DEFAULT_MAX_VERSION
              : DEFAULT_MAX_VERSION_LEGACY,
          FIPS_mode() ? DEFAULT_CIPHER_SUITES_FIPS : DEFAULT_CIPHER_SUITES,
          Runtime::runtimeFeatureEnabled("envoy.reloadable_features.pqc_default_ecdh_curves")
              ? (FIPS_mode() ? DEFAULT_CURVES_FIPS : DEFAULT_CURVES)
              : (FIPS_mode() ? DEFAULT_CURVES_FIPS_NO_PQC : DEFAULT_CURVES_NO_PQC),
          factory_context, creation_status),
      server_name_indication_(config.sni()), auto_host_sni_(config.auto_host_sni()),
      allow_renegotiation_(config.allow_renegotiation()),
      max_session_keys_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, max_session_keys, 1)) {
  SET_AND_RETURN_IF_NOT_OK(creation_status, creation_status);

  // BoringSSL treats this as a C string, so embedded NULL characters will not
  // be handled correctly.
  if (server_name_indication_.find('\0') != std::string::npos) {
    creation_status = absl::InvalidArgumentError("SNI names containing NULL-byte are not allowed");
    return;
  }

  // TODO(PiotrSikora): Support multiple TLS certificates.
  if ((config.common_tls_context().tls_certificates().size() +
       config.common_tls_context().tls_certificate_sds_secret_configs().size()) > 1 &&
      !config.common_tls_context().has_custom_tls_certificate_selector()) {
    creation_status = absl::InvalidArgumentError(
        "Multiple TLS certificates are not supported for client contexts");
    return;
  }

  if (config.common_tls_context().has_custom_tls_certificate_selector()) {
    const auto& provider_config = config.common_tls_context().custom_tls_certificate_selector();
    Ssl::UpstreamTlsCertificateSelectorConfigFactory& provider_factory =
        Config::Utility::getAndCheckFactory<Ssl::UpstreamTlsCertificateSelectorConfigFactory>(
            provider_config);
    ProtobufTypes::MessagePtr message = Config::Utility::translateAnyToFactoryConfig(
        provider_config.typed_config(), factory_context.messageValidationVisitor(),
        provider_factory);
    auto selector_factory = provider_factory.createUpstreamTlsCertificateSelectorFactory(
        *message, factory_context, *this);
    SET_AND_RETURN_IF_NOT_OK(selector_factory.status(), creation_status);
    tls_certificate_selector_factory_ = *std::move(selector_factory);
  }
}

void ClientContextConfigImpl::setSecretUpdateCallback(std::function<absl::Status()> callback) {
  auto callback_with_notify = [this, callback] {
    RETURN_IF_NOT_OK(callback());
    if (tls_certificate_selector_factory_) {
      return tls_certificate_selector_factory_->onConfigUpdate();
    }
    return absl::OkStatus();
  };
  ContextConfigImpl::setSecretUpdateCallback(callback_with_notify);
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
