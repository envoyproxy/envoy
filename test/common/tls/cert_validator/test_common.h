#pragma once

#include <memory>

#include "envoy/ssl/context.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/ssl_socket_extended_info.h"

#include "source/common/common/macros.h"
#include "source/common/common/matchers.h"

#include "test/test_common/utility.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

class TestSslExtendedSocketInfo : public Envoy::Ssl::SslExtendedSocketInfo {
public:
  TestSslExtendedSocketInfo() = default;

  void setCertificateValidationStatus(Envoy::Ssl::ClientValidationStatus validated) override {
    status_ = validated;
  }
  Envoy::Ssl::ClientValidationStatus certificateValidationStatus() const override {
    return status_;
  }

  Ssl::ValidateResultCallbackPtr createValidateResultCallback() override { return nullptr; };

  void onCertificateValidationCompleted(bool succeeded, bool) override {
    validate_result_ = succeeded ? Ssl::ValidateStatus::Successful : Ssl::ValidateStatus::Failed;
  }
  Ssl::ValidateStatus certificateValidationResult() const override { return validate_result_; }
  uint8_t certificateValidationAlert() const override { return SSL_AD_CERTIFICATE_UNKNOWN; }

  Ssl::CertificateSelectionCallbackPtr createCertificateSelectionCallback() override {
    return nullptr;
  }
  void setCertSelectionHandle(Ssl::SelectionHandleConstSharedPtr) override {}
  void onCertificateSelectionCompleted(const std::vector<Ssl::SelectedCertificate>& certificates,
                                       bool) override {
    cert_selection_result_ = !certificates.empty() ? Ssl::CertificateSelectionStatus::Successful
                                                   : Ssl::CertificateSelectionStatus::Failed;
  }
  void onCredentialSelected(const Ssl::TlsContext&) override {}
  Ssl::CertificateSelectionStatus certificateSelectionResult() const override {
    return cert_selection_result_;
  }

  void setCertificateValidationError(absl::string_view error_details) override {
    cert_validation_error_ = std::string(error_details);
  }
  absl::string_view certificateValidationError() const override { return cert_validation_error_; }

  void setValidatedCertChain(std::vector<bssl::UniquePtr<X509>>) override {}
  void setLocalSignatureAlgorithm(uint16_t) override {}
  uint16_t localSignatureAlgorithm() const override { return 0; }

private:
  Envoy::Ssl::ClientValidationStatus status_;
  Ssl::ValidateStatus validate_result_{Ssl::ValidateStatus::NotStarted};
  Ssl::CertificateSelectionStatus cert_selection_result_{
      Ssl::CertificateSelectionStatus::NotStarted};
  std::string cert_validation_error_;
};

class TestCertificateValidationContextConfig
    : public Envoy::Ssl::CertificateValidationContextConfig {
public:
  TestCertificateValidationContextConfig(
      envoy::config::core::v3::TypedExtensionConfig custom_config,
      bool allow_expired_certificate = false,
      std::vector<envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher>
          san_matchers = {},
      std::string ca_cert = "", std::optional<uint32_t> verify_depth = std::nullopt,
      bool suppress_client_ca_list = false)
      : allow_expired_certificate_(allow_expired_certificate), api_(Api::createApiForTest()),
        custom_validator_config_(custom_config), san_matchers_(san_matchers), ca_cert_(ca_cert),
        max_verify_depth_(verify_depth), suppress_client_ca_list_(suppress_client_ca_list) {};
  TestCertificateValidationContextConfig()
      : api_(Api::createApiForTest()), custom_validator_config_(std::nullopt) {};

  const std::string& caCert() const override { return ca_cert_; }
  const std::string& caCertPath() const override { return ca_cert_path_; }
  const std::string& caCertName() const override { return ca_cert_name_; }
  const std::string& certificateRevocationList() const override {
    CONSTRUCT_ON_FIRST_USE(std::string, "");
  }
  const std::string& certificateRevocationListPath() const final {
    CONSTRUCT_ON_FIRST_USE(std::string, "");
  }
  const std::vector<envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher>&
  subjectAltNameMatchers() const override {
    return san_matchers_;
  }
  const std::vector<std::string>& verifyCertificateHashList() const override {
    CONSTRUCT_ON_FIRST_USE(std::vector<std::string>);
  }
  const std::vector<std::string>& verifyCertificateSpkiList() const override {
    CONSTRUCT_ON_FIRST_USE(std::vector<std::string>);
  }
  bool allowExpiredCertificate() const override { return allow_expired_certificate_; }
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext::
      TrustChainVerification
      trustChainVerification() const override {
    return envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext::
        TrustChainVerification::
            CertificateValidationContext_TrustChainVerification_VERIFY_TRUST_CHAIN;
  }

  const std::optional<envoy::config::core::v3::TypedExtensionConfig>&
  customValidatorConfig() const override {
    return custom_validator_config_;
  }

  Api::Api& api() const override { return *api_; }
  bool onlyVerifyLeafCertificateCrl() const override { return false; }

  std::optional<uint32_t> maxVerifyDepth() const override { return max_verify_depth_; }
  bool autoSniSanMatch() const override { return auto_sni_san_match_; }

  bool suppressClientCaList() const override { return suppress_client_ca_list_; }

private:
  bool allow_expired_certificate_{false};
  Api::ApiPtr api_;
  const std::optional<envoy::config::core::v3::TypedExtensionConfig> custom_validator_config_;
  const std::vector<envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher>
      san_matchers_;
  const std::string ca_cert_;
  const std::string ca_cert_path_{"TEST_CA_CERT_PATH"};
  const std::string ca_cert_name_{"TEST_CA_CERT_NAME"};
  const std::optional<uint32_t> max_verify_depth_{std::nullopt};
  const bool auto_sni_san_match_{false};
  const bool suppress_client_ca_list_{false};
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
