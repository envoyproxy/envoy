#pragma once

#include <openssl/ssl.h>

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

#include "source/common/tls/cert_validator/default_validator.h"
#include "source/common/tls/cert_validator/factory.h"

#include "test/common/config/dummy_config.pb.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

// A cert validator which defers the validation by certain time.
class TimedCertValidator : public DefaultCertValidator {
public:
  TimedCertValidator(std::chrono::milliseconds validation_time_out_ms,
                     const Envoy::Ssl::CertificateValidationContextConfig* config, SslStats& stats,
                     Server::Configuration::CommonFactoryContext& context,
                     std::optional<std::string> expected_host_name)
      : DefaultCertValidator(config, stats, context),
        validation_time_out_ms_(validation_time_out_ms), expected_host_name_(expected_host_name) {}

  ValidationResults
  doVerifyCertChain(STACK_OF(X509)& cert_chain, Ssl::ValidateResultCallbackPtr callback,
                    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
                    SSL_CTX& ssl_ctx,
                    const CertValidator::ExtraValidationContext& validation_context, bool is_server,
                    absl::string_view host_name) override;

  bool validationStarted() const { return validation_timer_ != nullptr; }
  bool validationPending() const {
    return validation_timer_ != nullptr && validation_timer_->enabled();
  }
  void setOnValidationStartedCallback(std::function<void()> callback) {
    on_validation_started_ = std::move(callback);
  }
  void updateValidationTimeOutMs(std::chrono::milliseconds validation_time_out_ms) {
    validation_time_out_ms_ = validation_time_out_ms;
    if (validationPending()) {
      validation_timer_->enableTimer(validation_time_out_ms_);
    }
  }
  void setExpectedLocalAddress(absl::string_view expected_local_address) {
    expected_local_address_ = expected_local_address;
  }
  void setExpectedPeerAddress(absl::string_view expected_peer_address) {
    expected_peer_address_ = expected_peer_address;
  }

  bool supportsSessionResumption() const override { return supports_session_resumption_; }
  void setSupportsSessionResumption(bool supports_session_resumption) {
    supports_session_resumption_ = supports_session_resumption;
  }

private:
  Event::TimerPtr validation_timer_;
  std::chrono::milliseconds validation_time_out_ms_;
  std::function<void()> on_validation_started_;
  Ssl::ValidateResultCallbackPtr callback_;
  std::vector<std::string> cert_chain_in_str_;
  std::optional<std::string> expected_host_name_;
  std::optional<std::string> expected_local_address_;
  std::optional<std::string> expected_peer_address_;
  bool supports_session_resumption_{true};
};

class TimedCertValidatorFactory : public CertValidatorFactory {
public:
  // The value of `a` in a `DummyConfig` validator config that makes the validator not support
  // session resumption. The validator config isn't part of the session context id.
  static constexpr absl::string_view NoSessionResumption = "no_session_resumption";

  absl::StatusOr<CertValidatorPtr>
  createCertValidator(const Envoy::Ssl::CertificateValidationContextConfig* config, SslStats& stats,
                      Server::Configuration::CommonFactoryContext& context,
                      Stats::Scope& /*scope*/) override {
    auto validator = std::make_unique<TimedCertValidator>(validation_time_out_ms_, config, stats,
                                                          context, expected_host_name_);
    if (expected_peer_address_.has_value()) {
      validator->setExpectedPeerAddress(expected_peer_address_.value());
    }
    bool supports_session_resumption = supports_session_resumption_;
    if (config != nullptr && config->customValidatorConfig().has_value()) {
      test::common::config::DummyConfig dummy_config;
      if (config->customValidatorConfig()->typed_config().UnpackTo(&dummy_config) &&
          dummy_config.a() == NoSessionResumption) {
        supports_session_resumption = false;
      }
    }
    validator->setSupportsSessionResumption(supports_session_resumption);
    return validator;
  }

  std::string name() const override { return "envoy.tls.cert_validator.timed_cert_validator"; }

  void setValidationTimeOutMs(std::chrono::milliseconds validation_time_out_ms) {
    validation_time_out_ms_ = validation_time_out_ms;
  }

  void setExpectedHostName(const std::string host_name) { expected_host_name_ = host_name; }
  void setExpectedPeerAddress(absl::string_view expected_peer_address) {
    expected_peer_address_ = expected_peer_address;
  }
  void setSupportsSessionResumption(bool supports_session_resumption) {
    supports_session_resumption_ = supports_session_resumption;
  }

  void resetForTest() {
    validation_time_out_ms_ = std::chrono::milliseconds(5);
    expected_host_name_.reset();
    expected_peer_address_.reset();
    supports_session_resumption_ = true;
  }

private:
  std::chrono::milliseconds validation_time_out_ms_{5};
  std::optional<std::string> expected_host_name_;
  std::optional<std::string> expected_peer_address_;
  bool supports_session_resumption_{true};
};

DECLARE_FACTORY(TimedCertValidatorFactory);

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
