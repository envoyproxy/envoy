#include "source/extensions/transport_sockets/tls/cert_validator/dynamic_modules/config.h"

#include "envoy/common/exception.h"
#include "envoy/extensions/transport_sockets/tls/cert_validator/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/extensions/transport_sockets/tls/cert_validator/dynamic_modules/v3/dynamic_modules.pb.validate.h"
#include "envoy/router/string_accessor.h"

#include "source/common/config/utility.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"

#include "openssl/ssl.h"

// Callback implementations for the cert validator ABI. These are called by the module during
// do_verify_cert_chain.
extern "C" {
void envoy_dynamic_module_callback_cert_validator_set_error_details(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer error_details) {
  auto* call_context = static_cast<
      Envoy::Extensions::TransportSockets::Tls::DynamicModules::CertValidatorCallContext*>(
      config_envoy_ptr);
  if (error_details.ptr != nullptr && error_details.length > 0) {
    call_context->error_details = std::string(error_details.ptr, error_details.length);
  }
}

bool envoy_dynamic_module_callback_cert_validator_set_filter_state(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto* call_context = static_cast<
      Envoy::Extensions::TransportSockets::Tls::DynamicModules::CertValidatorCallContext*>(
      config_envoy_ptr);

  if (call_context->callbacks == nullptr || key.ptr == nullptr || value.ptr == nullptr) {
    return false;
  }

  call_context->callbacks->connection().streamInfo().filterState()->setData(
      absl::string_view(key.ptr, key.length),
      std::make_shared<Envoy::Router::StringAccessorImpl>(
          absl::string_view(value.ptr, value.length)),
      Envoy::StreamInfo::FilterState::LifeSpan::Connection);
  return true;
}

bool envoy_dynamic_module_callback_cert_validator_get_filter_state(
    envoy_dynamic_module_type_cert_validator_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  auto* call_context = static_cast<
      Envoy::Extensions::TransportSockets::Tls::DynamicModules::CertValidatorCallContext*>(
      config_envoy_ptr);

  if (call_context->callbacks == nullptr || key.ptr == nullptr) {
    value_out->ptr = nullptr;
    value_out->length = 0;
    return false;
  }

  std::string key_str(key.ptr, key.length);
  const auto* accessor = call_context->callbacks->connection()
                             .streamInfo()
                             .filterState()
                             ->getDataReadOnly<Envoy::Router::StringAccessor>(key_str);

  if (accessor == nullptr) {
    value_out->ptr = nullptr;
    value_out->length = 0;
    return false;
  }

  absl::string_view value = accessor->asString();
  value_out->ptr = const_cast<char*>(value.data());
  value_out->length = value.size();
  return true;
}
} // extern "C"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace DynamicModules {

DynamicModuleCertValidatorConfig::DynamicModuleCertValidatorConfig(
    const std::string& validator_name, const std::string& validator_config,
    Envoy::Extensions::DynamicModules::DynamicModulePtr dynamic_module)
    : validator_name_(validator_name), validator_config_(validator_config),
      dynamic_module_(std::move(dynamic_module)) {}

DynamicModuleCertValidatorConfig::~DynamicModuleCertValidatorConfig() {
  if (in_module_config_ != nullptr && on_config_destroy_ != nullptr) {
    on_config_destroy_(in_module_config_);
    in_module_config_ = nullptr;
  }
}

absl::StatusOr<DynamicModuleCertValidatorConfigSharedPtr> newDynamicModuleCertValidatorConfig(
    const std::string& validator_name, const std::string& validator_config,
    Envoy::Extensions::DynamicModules::DynamicModulePtr dynamic_module) {

  auto on_config_new = dynamic_module->getFunctionPointer<OnCertValidatorConfigNewType>(
      "envoy_dynamic_module_on_cert_validator_config_new");
  RETURN_IF_NOT_OK_REF(on_config_new.status());

  auto on_config_destroy = dynamic_module->getFunctionPointer<OnCertValidatorConfigDestroyType>(
      "envoy_dynamic_module_on_cert_validator_config_destroy");
  RETURN_IF_NOT_OK_REF(on_config_destroy.status());

  auto on_do_verify = dynamic_module->getFunctionPointer<OnCertValidatorDoVerifyCertChainType>(
      "envoy_dynamic_module_on_cert_validator_do_verify_cert_chain");
  RETURN_IF_NOT_OK_REF(on_do_verify.status());

  auto on_get_verify_mode = dynamic_module->getFunctionPointer<OnCertValidatorGetSslVerifyModeType>(
      "envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode");
  RETURN_IF_NOT_OK_REF(on_get_verify_mode.status());

  auto on_update_digest = dynamic_module->getFunctionPointer<OnCertValidatorUpdateDigestType>(
      "envoy_dynamic_module_on_cert_validator_update_digest");
  RETURN_IF_NOT_OK_REF(on_update_digest.status());

  auto config = std::make_shared<DynamicModuleCertValidatorConfig>(validator_name, validator_config,
                                                                   std::move(dynamic_module));

  config->on_config_destroy_ = on_config_destroy.value();
  config->on_do_verify_cert_chain_ = on_do_verify.value();
  config->on_get_ssl_verify_mode_ = on_get_verify_mode.value();
  config->on_update_digest_ = on_update_digest.value();

  // Create the in-module configuration.
  envoy_dynamic_module_type_envoy_buffer name_buffer = {validator_name.data(),
                                                        validator_name.size()};
  envoy_dynamic_module_type_envoy_buffer config_buffer = {validator_config.data(),
                                                          validator_config.size()};
  config->in_module_config_ =
      on_config_new.value()(static_cast<void*>(config.get()), name_buffer, config_buffer);

  if (config->in_module_config_ == nullptr) {
    return absl::InvalidArgumentError("Failed to initialize dynamic module cert validator config");
  }
  return config;
}

// DynamicModuleCertValidator implementation.

DynamicModuleCertValidator::DynamicModuleCertValidator(
    DynamicModuleCertValidatorConfigSharedPtr config, SslStats& stats)
    : config_(std::move(config)), stats_(stats) {}

absl::Status DynamicModuleCertValidator::addClientValidationContext(SSL_CTX* context,
                                                                    bool require_client_cert) {
  // ContextImpl has already installed the module's verify mode on the context together with
  // Envoy's custom verify callback. SSL_CTX_set_verify replaces only the mode and keeps that
  // callback, so start from the mode on the context, which a listener without
  // require_client_certificate must not weaken, and let require_client_certificate add the flags
  // that make a client certificate mandatory.
  int verify_mode = SSL_CTX_get_verify_mode(context);
  if (require_client_cert) {
    verify_mode |= SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
  }
  // BoringSSL ignores SSL_VERIFY_FAIL_IF_NO_PEER_CERT on a server unless SSL_VERIFY_PEER requests a
  // certificate, so a module that asks for a mandatory certificate gets the request too.
  if ((verify_mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) != 0) {
    verify_mode |= SSL_VERIFY_PEER;
  }
  SSL_CTX_set_verify(context, verify_mode, nullptr);
  return absl::OkStatus();
}

ValidationResults DynamicModuleCertValidator::doVerifyCertChain(
    STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr /*callback*/,
    const Network::TransportSocketOptionsConstSharedPtr& /*transport_socket_options*/,
    SSL_CTX& /*ssl_ctx*/, const CertValidator::ExtraValidationContext& validation_context,
    bool is_server, absl::string_view host_name) {

  const int num_certs = sk_X509_num(&cert_chain);
  if (num_certs == 0) {
    stats_.fail_verify_error_.inc();
    const char* error = "verify cert failed: empty cert chain";
    ENVOY_LOG(debug, error);
    return {ValidationResults::ValidationStatus::Failed,
            Envoy::Ssl::ClientValidationStatus::NoClientCertificate, std::nullopt, error};
  }

  // Encode certificates to DER. Each buffer is owned by der_owners for the duration of the module
  // call, so it is passed to the module without a second copy.
  std::vector<bssl::UniquePtr<uint8_t>> der_owners;
  der_owners.reserve(num_certs);
  std::vector<envoy_dynamic_module_type_envoy_buffer> cert_buffers(num_certs);
  for (int i = 0; i < num_certs; i++) {
    X509* cert = sk_X509_value(&cert_chain, i);
    uint8_t* der = nullptr;
    int der_len = i2d_X509(cert, &der);
    if (der_len <= 0 || der == nullptr) {
      stats_.fail_verify_error_.inc();
      const char* error = "verify cert failed: DER encoding error";
      ENVOY_LOG(debug, error);
      return {ValidationResults::ValidationStatus::Failed,
              Envoy::Ssl::ClientValidationStatus::Failed, std::nullopt, error};
    }
    der_owners.emplace_back(der);
    cert_buffers[i] = {reinterpret_cast<const char*>(der), static_cast<size_t>(der_len)};
  }

  envoy_dynamic_module_type_envoy_buffer host_name_buffer = {host_name.data(), host_name.size()};

  // Per-call state lives on the stack so concurrent verification on different worker threads does
  // not share it. The module receives a pointer to this context as the verify envoy pointer and
  // passes it back to the error details and filter state callbacks.
  CertValidatorCallContext call_context;
  call_context.callbacks = validation_context.callbacks;

  // Call the module's verify function.
  auto result = config_->on_do_verify_cert_chain_(
      static_cast<void*>(&call_context), config_->in_module_config_, cert_buffers.data(),
      static_cast<size_t>(num_certs), host_name_buffer, is_server);

  // Translate the result.
  ValidationResults::ValidationStatus status;
  if (result.status == envoy_dynamic_module_type_cert_validator_validation_status_Successful) {
    status = ValidationResults::ValidationStatus::Successful;
  } else {
    status = ValidationResults::ValidationStatus::Failed;
    stats_.fail_verify_error_.inc();
  }

  Envoy::Ssl::ClientValidationStatus detailed_status;
  switch (result.detailed_status) {
  case envoy_dynamic_module_type_cert_validator_client_validation_status_NotValidated:
    detailed_status = Envoy::Ssl::ClientValidationStatus::NotValidated;
    break;
  case envoy_dynamic_module_type_cert_validator_client_validation_status_Validated:
    detailed_status = Envoy::Ssl::ClientValidationStatus::Validated;
    break;
  case envoy_dynamic_module_type_cert_validator_client_validation_status_NoClientCertificate:
    detailed_status = Envoy::Ssl::ClientValidationStatus::NoClientCertificate;
    break;
  case envoy_dynamic_module_type_cert_validator_client_validation_status_Failed:
    detailed_status = Envoy::Ssl::ClientValidationStatus::Failed;
    break;
  default:
    detailed_status = Envoy::Ssl::ClientValidationStatus::NotValidated;
    break;
  }

  std::optional<uint8_t> tls_alert;
  if (result.has_tls_alert) {
    tls_alert = result.tls_alert;
  }

  if (call_context.error_details.has_value()) {
    ENVOY_LOG(debug, "verify cert failed: {}", call_context.error_details.value());
  }

  return {status, detailed_status, tls_alert, call_context.error_details};
}

absl::StatusOr<int>
DynamicModuleCertValidator::initializeSslContexts(std::vector<SSL_CTX*> /*contexts*/,
                                                  bool handshaker_provides_certificates,
                                                  Stats::Scope& /*scope*/) {
  return config_->on_get_ssl_verify_mode_(config_->in_module_config_,
                                          handshaker_provides_certificates);
}

void DynamicModuleCertValidator::updateDigestForSessionId(bssl::ScopedEVP_MD_CTX& md,
                                                          uint8_t hash_buffer[EVP_MAX_MD_SIZE],
                                                          unsigned hash_length) {
  envoy_dynamic_module_type_module_buffer digest_data = {nullptr, 0};
  config_->on_update_digest_(config_->in_module_config_, &digest_data);

  if (digest_data.ptr != nullptr && digest_data.length > 0) {
    EVP_DigestUpdate(md.get(), digest_data.ptr, digest_data.length);
  }

  // Also hash the validator name and config to ensure uniqueness.
  const auto& name = config_->validatorName();
  const auto& config = config_->validatorConfig();
  EVP_DigestUpdate(md.get(), name.data(), name.size());
  EVP_DigestUpdate(md.get(), config.data(), config.size());

  // Silence unused parameter warnings.
  (void)hash_buffer;
  (void)hash_length;
}

std::optional<uint32_t> DynamicModuleCertValidator::daysUntilFirstCertExpires() const {
  return std::nullopt;
}

std::string DynamicModuleCertValidator::getCaFileName() const { return ""; }

std::vector<Envoy::Ssl::CertificateDetailsPtr>
DynamicModuleCertValidator::getCaCertInformation() const {
  return {};
}

// Factory implementation.

absl::StatusOr<CertValidatorPtr> DynamicModuleCertValidatorFactory::createCertValidator(
    const Envoy::Ssl::CertificateValidationContextConfig* config, SslStats& stats,
    Server::Configuration::CommonFactoryContext& context, Stats::Scope& /*scope*/) {
  ASSERT(config != nullptr);
  ASSERT(config->customValidatorConfig().has_value());

  // Parse the dynamic module cert validator config from the typed_config.
  envoy::extensions::transport_sockets::tls::cert_validator::dynamic_modules::v3::
      DynamicModuleCertValidatorConfig proto_config;
  auto status = Config::Utility::translateOpaqueConfig(
      config->customValidatorConfig().value().typed_config(),
      ProtobufMessage::getStrictValidationVisitor(), proto_config);
  RETURN_IF_NOT_OK(status);

  const auto& module_config = proto_config.dynamic_module_config();
  // Cert validators do not support remote module sources, so no server factory context, init
  // manager or async callback is passed; only the synchronous local-file and by-name paths can
  // succeed here, and the load failure is counted on the common context.
  if (module_config.has_module() && module_config.module().has_remote()) {
    Envoy::Extensions::DynamicModules::incrementLoadFailure(
        context, proto_config.validator_name(),
        Envoy::Extensions::DynamicModules::RemoteFetchErrorStat);
    return absl::InvalidArgumentError(
        "Dynamic module cert validator does not support remote module sources");
  }
  // The memory limit is applied after the load, so that a module that does not accept it counts
  // memory_limit_error.
  Envoy::Extensions::DynamicModules::ProtoDynamicModuleConfig load_config = module_config;
  load_config.clear_memory_limit_bytes();
  auto load_result = Envoy::Extensions::DynamicModules::newDynamicModuleByConfig(
      load_config, proto_config.validator_name());
  if (!load_result.ok()) {
    Envoy::Extensions::DynamicModules::incrementLoadFailure(
        context, proto_config.validator_name(),
        Envoy::Extensions::DynamicModules::ModuleLoadErrorStat);
    return load_result.status();
  }
  auto dynamic_module = std::move(load_result->loaded);
  RETURN_IF_NOT_OK(Envoy::Extensions::DynamicModules::applyConfiguredMemoryLimit(
      module_config, *dynamic_module, context, proto_config.validator_name()));

  std::string validator_config_str;
  if (proto_config.has_validator_config()) {
    auto config_or_error = MessageUtil::knownAnyToBytes(proto_config.validator_config());
    if (!config_or_error.ok()) {
      Envoy::Extensions::DynamicModules::incrementLoadFailure(
          context, proto_config.validator_name(),
          Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
      return config_or_error.status();
    }
    validator_config_str = std::move(config_or_error.value());
  }

  auto factory_config_or_error = newDynamicModuleCertValidatorConfig(
      proto_config.validator_name(), validator_config_str, std::move(dynamic_module));
  if (!factory_config_or_error.ok()) {
    Envoy::Extensions::DynamicModules::incrementLoadFailure(
        context, proto_config.validator_name(),
        Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
    return factory_config_or_error.status();
  }

  return std::make_unique<DynamicModuleCertValidator>(std::move(factory_config_or_error.value()),
                                                      stats);
}

REGISTER_FACTORY(DynamicModuleCertValidatorFactory, CertValidatorFactory);

} // namespace DynamicModules
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
