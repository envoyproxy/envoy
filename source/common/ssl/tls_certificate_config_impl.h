#pragma once

#include <optional>
#include <string>

#include "envoy/api/api.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/ssl/private_key/private_key.h"
#include "envoy/ssl/tls_certificate_config.h"

namespace Envoy {
namespace Ssl {

class TlsCertificateConfigImpl : public TlsCertificateConfig {
public:
  // certificate_name is the name of the certificate, such as the name of the SDS secret that
  // delivers it. The name field of the config takes precedence over it. If neither is set, the
  // name is generated from the certificate data that is loaded.
  static absl::StatusOr<TlsCertificateConfigImpl>
  create(const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& config,
         Server::Configuration::TransportSocketFactoryContext& factory_context, Api::Api& api,
         const std::string& certificate_name);

  TlsCertificateConfigImpl(TlsCertificateConfigImpl&& other) = default;

  const std::string& certificateChain() const override { return certificate_chain_; }
  const std::string& certificateChainPath() const override { return certificate_chain_path_; }
  const std::string& certificateName() const override { return certificate_name_; }
  const std::string& privateKey() const override { return private_key_; }
  const std::string& privateKeyPath() const override { return private_key_path_; }
  const std::string& pkcs12() const override { return pkcs12_; }
  const std::string& pkcs12Path() const override { return pkcs12_path_; }
  const std::string& password() const override { return password_; }
  const std::string& passwordPath() const override { return password_path_; }
  const std::vector<uint8_t>& ocspStaple() const override { return ocsp_staple_; }
  const std::string& ocspStaplePath() const override { return ocsp_staple_path_; }
  Envoy::Ssl::PrivateKeyMethodProviderSharedPtr privateKeyMethod() const override {
    return private_key_method_;
  }
  const TlsParams* tlsParams() const override {
    return tls_params_.has_value() ? &tls_params_.value() : nullptr;
  }

private:
  TlsCertificateConfigImpl(
      const envoy::extensions::transport_sockets::tls::v3::TlsCertificate& config,
      Server::Configuration::TransportSocketFactoryContext& factory_context, Api::Api& api,
      absl::Status& creation_status, const std::string& certificate_name);

  const std::string certificate_chain_;
  const std::string certificate_chain_path_;
  const std::string private_key_;
  const std::string private_key_path_;
  const std::string pkcs12_;
  const std::string pkcs12_path_;
  const std::string password_;
  const std::string password_path_;
  const std::vector<uint8_t> ocsp_staple_;
  const std::string ocsp_staple_path_;
  // Declared after the certificate data that it can be generated from.
  const std::string certificate_name_;
  Envoy::Ssl::PrivateKeyMethodProviderSharedPtr private_key_method_;
  std::optional<TlsParams> tls_params_;
};

} // namespace Ssl
} // namespace Envoy
