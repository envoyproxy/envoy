#include "source/common/ssl/certificate_validation_context_config_impl.h"

#include "envoy/common/exception.h"
#include "envoy/config/core/v3/extension.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"

#include "source/common/common/empty_string.h"
#include "source/common/common/fmt.h"
#include "source/common/common/logger.h"
#include "source/common/config/datasource.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/utility.h"

#include "absl/strings/str_cat.h"
#include "spdlog/spdlog.h"

namespace Envoy {
namespace Ssl {

namespace {

// Returns the name of the CA certificates of a validation context that has neither a configured
// name nor the name of an SDS secret, from the trusted CA data that was loaded for it. The name
// keys the per-certificate stats, so the validation contexts of a scope must get distinct names.
std::string generateCaCertName(
    const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& config,
    absl::string_view ca_cert) {
  std::string name = "unnamed_ca_cert";
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_distinct_unnamed_certificate_names")) {
    // Only `inline_bytes` contributes, so CA certificates loaded from a file, an inline string or
    // an environment variable all get the same name.
    if (config.has_trusted_ca()) {
      absl::StrAppend(&name, "_",
                      Extensions::TransportSockets::Tls::Utility::generateCertificateHash(
                          config.trusted_ca().inline_bytes()));
    }
    return name;
  }
  // The trusted CA data, as loaded from any data source type. For `inline_bytes`, this is the same
  // hash as above. It is only empty without trusted_ca.
  if (!ca_cert.empty()) {
    absl::StrAppend(&name, "_",
                    Extensions::TransportSockets::Tls::Utility::generateCertificateHash(ca_cert));
  }
  return name;
}

} // namespace

static const std::string INLINE_STRING = "<inline>";

CertificateValidationContextConfigImpl::CertificateValidationContextConfigImpl(
    std::string ca_cert, std::string certificate_revocation_list,
    const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& config,
    bool auto_sni_san_match, Api::Api& api, const std::string& ca_cert_name)
    : ca_cert_(ca_cert),
      ca_cert_path_(Config::DataSource::getPath(config.trusted_ca())
                        .value_or(ca_cert_.empty() ? EMPTY_STRING : INLINE_STRING)),
      ca_cert_name_(!config.name().empty()  ? config.name()
                    : !ca_cert_name.empty() ? ca_cert_name
                                            : generateCaCertName(config, ca_cert_)),
      certificate_revocation_list_(certificate_revocation_list),
      certificate_revocation_list_path_(
          Config::DataSource::getPath(config.crl())
              .value_or(certificate_revocation_list_.empty() ? EMPTY_STRING : INLINE_STRING)),
      subject_alt_name_matchers_(getSubjectAltNameMatchers(config)),
      verify_certificate_hash_list_(config.verify_certificate_hash().begin(),
                                    config.verify_certificate_hash().end()),
      verify_certificate_spki_list_(config.verify_certificate_spki().begin(),
                                    config.verify_certificate_spki().end()),
      allow_expired_certificate_(config.allow_expired_certificate()),
      trust_chain_verification_(config.trust_chain_verification()),
      custom_validator_config_(
          config.has_custom_validator_config()
              ? std::make_optional<envoy::config::core::v3::TypedExtensionConfig>(
                    config.custom_validator_config())
              : std::nullopt),
      api_(api), only_verify_leaf_cert_crl_(config.only_verify_leaf_cert_crl()),
      max_verify_depth_(config.has_max_verify_depth()
                            ? std::optional<uint32_t>(config.max_verify_depth().value())
                            : std::nullopt),
      auto_sni_san_match_(auto_sni_san_match),
      suppress_client_ca_list_(config.suppress_client_ca_list()) {}

absl::StatusOr<std::unique_ptr<CertificateValidationContextConfigImpl>>
CertificateValidationContextConfigImpl::create(
    const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& context,
    bool auto_sni_san_match, Api::Api& api, const std::string& name) {
  const bool allow_empty_trusted_ca = !context.has_trusted_ca();
  auto ca_or_error = Config::DataSource::read(context.trusted_ca(), allow_empty_trusted_ca, api);
  RETURN_IF_NOT_OK_REF(ca_or_error.status());
  auto list_or_error = Config::DataSource::read(context.crl(), true, api);
  RETURN_IF_NOT_OK_REF(list_or_error.status());
  auto config = std::unique_ptr<CertificateValidationContextConfigImpl>(
      new CertificateValidationContextConfigImpl(*ca_or_error, *list_or_error, context,
                                                 auto_sni_san_match, api, name));
  absl::Status status = config->initialize();
  if (status.ok()) {
    return config;
  }
  return status;
}

absl::Status CertificateValidationContextConfigImpl::initialize() {
  if (ca_cert_.empty() && custom_validator_config_ == std::nullopt) {
    if (!certificate_revocation_list_.empty()) {
      return absl::InvalidArgumentError(fmt::format("Failed to load CRL from {} without trusted CA",
                                                    certificateRevocationListPath()));
    }
    if (!subject_alt_name_matchers_.empty()) {
      return absl::InvalidArgumentError("SAN-based verification of peer certificates without "
                                        "trusted CA is insecure and not allowed");
    }
    if (allow_expired_certificate_) {
      return absl::InvalidArgumentError(
          "Certificate validity period is always ignored without trusted CA");
    }
  }
  return absl::OkStatus();
}

std::vector<envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher>
CertificateValidationContextConfigImpl::getSubjectAltNameMatchers(
    const envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& config) {
  std::vector<envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher>
      subject_alt_name_matchers(config.match_typed_subject_alt_names().begin(),
                                config.match_typed_subject_alt_names().end());
  // If typed subject alt name matchers are provided in the config, don't check
  // for the deprecated non-typed field.
  if (!subject_alt_name_matchers.empty()) {
    // Warn that we're ignoring the deprecated san matcher field, if both are
    // specified.
    if (!config.match_subject_alt_names().empty()) {
      ENVOY_LOG_MISC(warn,
                     "Ignoring match_subject_alt_names as match_typed_subject_alt_names is also "
                     "specified, and the former is deprecated.");
    }
    return subject_alt_name_matchers;
  }
  // Handle deprecated string type san matchers without san type specified, by
  // creating a matcher for each supported type.
  // Note: This does not handle otherName type
  for (const envoy::type::matcher::v3::StringMatcher& matcher : config.match_subject_alt_names()) {
    static constexpr std::array<
        envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::SanType, 4>
        san_types{envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::DNS,
                  envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::URI,
                  envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::EMAIL,
                  envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::IP_ADDRESS};
    for (const auto san_type : san_types) {
      subject_alt_name_matchers.emplace_back();
      subject_alt_name_matchers.back().set_san_type(san_type);
      *subject_alt_name_matchers.back().mutable_matcher() = matcher;
    }
  }
  return subject_alt_name_matchers;
}

} // namespace Ssl
} // namespace Envoy
