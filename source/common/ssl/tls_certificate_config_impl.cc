#include "source/common/ssl/tls_certificate_config_impl.h"

#include "envoy/common/exception.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/server/transport_socket_config.h"

#include "source/common/common/empty_string.h"
#include "source/common/common/fmt.h"
#include "source/common/config/datasource.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Ssl {

namespace {

// Either return the supplied string, or set error and return an empty string
// string.
std::string maybeSet(absl::StatusOr<std::string> to_set, absl::Status error) {
  if (to_set.status().ok()) {
    return std::move(to_set.value());
  }
  error = to_set.status();
  return "";
}

std::vector<uint8_t> maybeReadOcspStaple(const envoy::config::core::v3::DataSource& source,
                                         Api::Api& api, absl::Status& creation_status) {
  auto staple_or_error = Config::DataSource::read(source, true, api);
  if (!staple_or_error.ok()) {
    creation_status = staple_or_error.status();
    return {};
  }
  const std::string& staple = staple_or_error.value();

  if (source.specifier_case() ==
      envoy::config::core::v3::DataSource::SpecifierCase::kInlineString) {
    creation_status =
        absl::InvalidArgumentError("OCSP staple cannot be provided via inline_string");
    return {};
  }

  return {staple.begin(), staple.end()};
}

// Returns the name of a certificate that has neither a configured name nor the name of an SDS
// secret, from the certificate chain or PKCS#12 data that was loaded for it. The name keys the
// per-certificate stats, so the certificates of a context must get distinct names.
std::string
generateCertificateName(const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& config,
                        absl::string_view certificate_chain, absl::string_view pkcs12) {
  std::string name = "unnamed_cert_";
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.tls_distinct_unnamed_certificate_names")) {
    // Only `inline_bytes` contributes, so certificates loaded from a file, an inline string or an
    // environment variable all get the same name.
    if (config.has_certificate_chain()) {
      absl::StrAppend(&name, Extensions::TransportSockets::Tls::Utility::generateCertificateHash(
                                 config.certificate_chain().inline_bytes()));
    }
    return name;
  }
  // The certificate chain, or the PKCS#12 data that holds it, as loaded from any data source type.
  // For `inline_bytes`, this is the same hash as above.
  absl::StrAppend(&name, Extensions::TransportSockets::Tls::Utility::generateCertificateHash(
                             config.has_pkcs12() ? pkcs12 : certificate_chain));
  return name;
}

} // namespace

static const std::string INLINE_STRING = "<inline>";

absl::StatusOr<TlsCertificateConfigImpl> TlsCertificateConfigImpl::create(
    const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context, Api::Api& api,
    const std::string& certificate_name) {
  absl::Status creation_status = absl::OkStatus();
  TlsCertificateConfigImpl ret(config, factory_context, api, creation_status, certificate_name);
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

TlsCertificateConfigImpl::TlsCertificateConfigImpl(
    const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& config,
    Server::Configuration::TransportSocketFactoryContext& factory_context, Api::Api& api,
    absl::Status& creation_status, const std::string& certificate_name)
    : certificate_chain_(maybeSet(Config::DataSource::read(config.certificate_chain(), true, api),
                                  creation_status)),
      certificate_chain_path_(
          Config::DataSource::getPath(config.certificate_chain())
              .value_or(certificate_chain_.empty() ? EMPTY_STRING : INLINE_STRING)),
      private_key_(
          maybeSet(Config::DataSource::read(config.private_key(), true, api), creation_status)),
      private_key_path_(Config::DataSource::getPath(config.private_key())
                            .value_or(private_key_.empty() ? EMPTY_STRING : INLINE_STRING)),
      pkcs12_(maybeSet(Config::DataSource::read(config.pkcs12(), true, api), creation_status)),
      pkcs12_path_(Config::DataSource::getPath(config.pkcs12())
                       .value_or(pkcs12_.empty() ? EMPTY_STRING : INLINE_STRING)),
      password_(maybeSet(Config::DataSource::read(config.password(), true, api), creation_status)),
      password_path_(Config::DataSource::getPath(config.password())
                         .value_or(password_.empty() ? EMPTY_STRING : INLINE_STRING)),
      ocsp_staple_(maybeReadOcspStaple(config.ocsp_staple(), api, creation_status)),
      ocsp_staple_path_(Config::DataSource::getPath(config.ocsp_staple())
                            .value_or(ocsp_staple_.empty() ? EMPTY_STRING : INLINE_STRING)),
      certificate_name_(!config.name().empty() ? config.name()
                        : !certificate_name.empty()
                            ? certificate_name
                            : generateCertificateName(config, certificate_chain_, pkcs12_)),
      private_key_method_(nullptr) {
  // If creation_status was invalid as part of the data members init, there's no
  // need to continue with the update.
  RETURN_ONLY_IF_NOT_OK_REF(creation_status);
  if (config.has_pkcs12()) {
    if (config.has_private_key()) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Certificate configuration can't have both pkcs12 and private_key"));
    }
    if (config.has_certificate_chain()) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Certificate configuration can't have both pkcs12 and certificate_chain"));
    }
    if (config.has_private_key_provider()) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Certificate configuration can't have both pkcs12 and private_key_provider"));
    }
  } else {
    if (config.has_private_key_provider()) {
      private_key_method_ =
          factory_context.serverFactoryContext()
              .sslContextManager()
              .privateKeyMethodManager()
              .createPrivateKeyMethodProvider(config.private_key_provider(), factory_context);
      if (private_key_method_ == nullptr ||
          (!private_key_method_->isAvailable() && !config.private_key_provider().fallback())) {
        creation_status =
            absl::InvalidArgumentError(fmt::format("Failed to load private key provider: {}",
                                                   config.private_key_provider().provider_name()));
        return;
      }

      if (!private_key_method_->isAvailable()) {
        private_key_method_ = nullptr;
      }
    }
    if (certificate_chain_.empty()) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Failed to load incomplete certificate from {}: certificate chain not set",
                      certificate_chain_path_));
    }

    if (private_key_.empty() && private_key_method_ == nullptr) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Failed to load incomplete private key from path: {}", private_key_path_));
    }
  }
  RETURN_ONLY_IF_NOT_OK_REF(creation_status);
  if (config.has_tls_params()) {
    const auto& params = config.tls_params();
    if (!params.tls13_cipher_suites().empty() || !params.client_signature_algorithms().empty()) {
      creation_status = absl::InvalidArgumentError(
          "tls13_cipher_suites and client_signature_algorithms are supported only in "
          "common_tls_context.tls_params");
      return;
    }
    tls_params_ = TlsParams{
        .min_protocol_version = params.tls_minimum_protocol_version(),
        .max_protocol_version = params.tls_maximum_protocol_version(),
        .cipher_suites = absl::StrJoin(params.cipher_suites(), ":"),
        .ecdh_curves = absl::StrJoin(params.ecdh_curves(), ":"),
        .signature_algorithms = absl::StrJoin(params.signature_algorithms(), ":"),
        .compliance_policy =
            Extensions::TransportSockets::Tls::Utility::compliancePolicyFromProto(params),
    };
  }
}

} // namespace Ssl
} // namespace Envoy
