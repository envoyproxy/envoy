#pragma once

#include <sys/types.h>

#include <cstdint>
#include <optional>

#include "envoy/network/connection.h"
#include "envoy/network/transport_socket.h"
#include "envoy/secret/secret_callbacks.h"
#include "envoy/server/options.h"
#include "envoy/ssl/handshaker.h"
#include "envoy/ssl/private_key/private_key_callbacks.h"
#include "envoy/ssl/ssl_socket_extended_info.h"
#include "envoy/ssl/ssl_socket_state.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/logger.h"
#include "source/common/tls/connection_info_impl_base.h"
#include "source/common/tls/stats.h"
#include "source/common/tls/utility.h"

#include "absl/container/node_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

class SslHandshakerImpl;
class SslExtendedSocketInfoImpl;

class ValidateResultCallbackImpl : public Ssl::ValidateResultCallback {
public:
  ValidateResultCallbackImpl(Event::Dispatcher& dispatcher,
                             SslExtendedSocketInfoImpl& extended_socket_info)
      : dispatcher_(dispatcher), extended_socket_info_(extended_socket_info) {}

  Event::Dispatcher& dispatcher() override { return dispatcher_; }

  void onCertValidationResult(bool succeeded, Ssl::ClientValidationStatus detailed_status,
                              const std::string& error_details, uint8_t tls_alert) override;

  void onSslHandshakeCancelled();

private:
  Event::Dispatcher& dispatcher_;
  OptRef<SslExtendedSocketInfoImpl> extended_socket_info_;
};

class CertificateSelectionCallbackImpl : public Ssl::CertificateSelectionCallback,
                                         protected Logger::Loggable<Logger::Id::connection> {
public:
  CertificateSelectionCallbackImpl(Event::Dispatcher& dispatcher,
                                   SslExtendedSocketInfoImpl& extended_socket_info)
      : dispatcher_(dispatcher), extended_socket_info_(extended_socket_info) {}

  Event::Dispatcher& dispatcher() override { return dispatcher_; }

  void
  onCertificateSelectionResult(absl::Span<const Ssl::SelectedCertificate> certificates) override;

  void onSslHandshakeCancelled();

private:
  Event::Dispatcher& dispatcher_;
  OptRef<SslExtendedSocketInfoImpl> extended_socket_info_;
};

class SslExtendedSocketInfoImpl : public Envoy::Ssl::SslExtendedSocketInfo {
public:
  explicit SslExtendedSocketInfoImpl(SslHandshakerImpl& handshaker) : ssl_handshaker_(handshaker) {}
  // Overridden to notify cert_validate_result_callback_ that the handshake has been cancelled.
  ~SslExtendedSocketInfoImpl() override;

  void setCertificateValidationStatus(Envoy::Ssl::ClientValidationStatus validated) override;
  Envoy::Ssl::ClientValidationStatus certificateValidationStatus() const override;
  Ssl::ValidateResultCallbackPtr createValidateResultCallback() override;
  void onCertificateValidationCompleted(bool succeeded, bool async) override;
  Ssl::ValidateStatus certificateValidationResult() const override {
    return cert_validation_result_;
  }
  uint8_t certificateValidationAlert() const override { return cert_validation_alert_; }

  void setCertificateValidationAlert(uint8_t alert) { cert_validation_alert_ = alert; }

  Ssl::CertificateSelectionCallbackPtr createCertificateSelectionCallback() override;
  void setCertSelectionHandle(Ssl::SelectionHandleConstSharedPtr cert_selection_handle) override {
    ASSERT(cert_selection_handle_ == nullptr);
    cert_selection_handle_ = std::move(cert_selection_handle);
  }
  void onCertificateSelectionCompleted(absl::Span<const Ssl::SelectedCertificate> certificates,
                                       bool async) override;
  void onServerHandshakeProgress() override;
  // Returns the certificate that the TLS library selected from credentials, or nullptr if it
  // didn't select one.
  X509* credentialCertificate() const { return credential_certificate_.get(); }
  Ssl::CertificateSelectionStatus certificateSelectionResult() const override {
    return cert_selection_result_;
  }

  void setCertificateValidationError(absl::string_view error_details) override {
    cert_validation_error_ = std::string(error_details);
  }
  absl::string_view certificateValidationError() const override { return cert_validation_error_; }

  void setValidatedCertChain(std::vector<bssl::UniquePtr<X509>> chain) override;

  void setLocalSignatureAlgorithm(uint16_t sigalg) override { local_signature_algorithm_ = sigalg; }
  uint16_t localSignatureAlgorithm() const override { return local_signature_algorithm_; }

private:
  // What remains to be counted for the certificates applied to the connection, once the TLS
  // library has parsed the ClientHello's extensions and, for credentials, selected one.
  enum class PendingCount {
    None,
    // The selection of the credential that the TLS library selects, and whether its OCSP response
    // is stapled.
    Credential,
    // Whether the OCSP response of the certificate whose SSL_CTX was applied is stapled.
    SslCtx,
  };

  // Applies the selected certificates to the connection. Returns false if that fails.
  bool applySelectedCertificates(absl::Span<const Ssl::SelectedCertificate> certificates);

  Envoy::Ssl::ClientValidationStatus certificate_validation_status_{
      Envoy::Ssl::ClientValidationStatus::NotValidated};
  SslHandshakerImpl& ssl_handshaker_;
  // Latch the in-flight async cert validation callback.
  // nullopt if there is none.
  OptRef<ValidateResultCallbackImpl> cert_validate_result_callback_;
  // Stores the TLS alert.
  uint8_t cert_validation_alert_{SSL_AD_CERTIFICATE_UNKNOWN};
  // Stores the validation result if there is any.
  // nullopt if no validation has ever been kicked off.
  Ssl::ValidateStatus cert_validation_result_{Ssl::ValidateStatus::NotStarted};
  // Latch the in-flight cert selection callback.
  // nullopt if there is none.
  OptRef<CertificateSelectionCallbackImpl> cert_selection_callback_{std::nullopt};
  // Stores the cert selection result if there is any.
  // NotStarted if no cert selection has ever been kicked off.
  Ssl::CertificateSelectionStatus cert_selection_result_{
      Ssl::CertificateSelectionStatus::NotStarted};
  // The certificate that the TLS library selected from credentials, once it has.
  bssl::UniquePtr<X509> credential_certificate_;
  PendingCount pending_count_{PendingCount::None};
  // Whether the OCSP response is stapled, for PendingCount::SslCtx.
  bool ssl_ctx_staple_{false};
  // With envoy.reloadable_features.tls_certificate_selection_v2, the stats of the context that the
  // connection was created from, which selected the certificates, where whether the OCSP response
  // is stapled is counted. Null otherwise.
  SslStats* ocsp_stats_{};
  // Stores the detailed certificate validation error message.
  std::string cert_validation_error_;
  // Stores additional per-connection data needed by the certificate selector.
  Ssl::SelectionHandleConstSharedPtr cert_selection_handle_;
  uint16_t local_signature_algorithm_{0};
};

class SslHandshakerImpl : public ConnectionInfoImplBase,
                          public Ssl::Handshaker,
                          protected Logger::Loggable<Logger::Id::connection> {
public:
  SslHandshakerImpl(bssl::UniquePtr<SSL> ssl, int ssl_extended_socket_info_index,
                    Ssl::HandshakeCallbacks* handshake_callbacks);

  // Ssl::ConnectionInfo
  bool peerCertificateValidated() const override;

  // ConnectionInfoImplBase
  SSL* ssl() const override { return ssl_.get(); }

  // Ssl::Handshaker
  Network::PostIoAction doHandshake() override;

  Ssl::SocketState state() const { return state_; }
  void setState(Ssl::SocketState state) { state_ = state; }
  Ssl::HandshakeCallbacks* handshakeCallbacks() { return handshake_callbacks_; }

  void setValidatedCertChain(std::vector<bssl::UniquePtr<X509>> chain) {
    validated_chain_ = std::move(chain);
  }
  // Returns the direct issuer from the validated chain, or nullptr if unavailable.
  X509* validatedPeerIssuer() const override {
    return validated_chain_.size() >= 2 ? validated_chain_[1].get() : nullptr;
  }
  // Returns the validated peer certificate chain (leaf first).
  OptRef<const std::vector<bssl::UniquePtr<X509>>> validatedPeerCertChain() const override {
    if (validated_chain_.empty()) {
      return std::nullopt;
    }
    return validated_chain_;
  }

  bssl::UniquePtr<SSL> ssl_;

protected:
  // ConnectionInfoImplBase
  // The TLS library forgets the certificate that it selected from credentials after the handshake,
  // and the connection has no certificate of its own then.
  X509* localCertificate() const override {
    X509* cert = extended_socket_info_.credentialCertificate();
    return cert != nullptr ? cert : ConnectionInfoImplBase::localCertificate();
  }

private:
  Ssl::HandshakeCallbacks* handshake_callbacks_;

  Ssl::SocketState state_{Ssl::SocketState::HandshakeWaitingForConnectionData};
  mutable SslExtendedSocketInfoImpl extended_socket_info_;
  std::vector<bssl::UniquePtr<X509>> validated_chain_;
};

using SslHandshakerImplSharedPtr = std::shared_ptr<SslHandshakerImpl>;

class HandshakerFactoryContextImpl : public Ssl::HandshakerFactoryContext {
public:
  HandshakerFactoryContextImpl(Api::Api& api, const Server::Options& options,
                               absl::string_view alpn_protocols,
                               Singleton::Manager& singleton_manager,
                               Server::ServerLifecycleNotifier& lifecycle_notifier)
      : api_(api), options_(options), alpn_protocols_(alpn_protocols),
        singleton_manager_(singleton_manager), lifecycle_notifier_(lifecycle_notifier) {}

  // HandshakerFactoryContext
  Api::Api& api() override { return api_; }
  const Server::Options& options() const override { return options_; }
  absl::string_view alpnProtocols() const override { return alpn_protocols_; }
  Singleton::Manager& singletonManager() override { return singleton_manager_; }
  Server::ServerLifecycleNotifier& lifecycleNotifier() override { return lifecycle_notifier_; }

private:
  Api::Api& api_;
  const Server::Options& options_;
  const std::string alpn_protocols_;
  Singleton::Manager& singleton_manager_;
  Server::ServerLifecycleNotifier& lifecycle_notifier_;
};

class HandshakerFactoryImpl : public Ssl::HandshakerFactory {
public:
  std::string name() const override { return "envoy.default_tls_handshaker"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new Envoy::Protobuf::Struct()};
  }

  Ssl::HandshakerFactoryCb createHandshakerCb(const Protobuf::Message&,
                                              Ssl::HandshakerFactoryContext&,
                                              ProtobufMessage::ValidationVisitor&) override {
    // The default HandshakerImpl doesn't take a config or use the HandshakerFactoryContext.
    return [](bssl::UniquePtr<SSL> ssl, int ssl_extended_socket_info_index,
              Ssl::HandshakeCallbacks* handshake_callbacks) {
      return std::make_shared<SslHandshakerImpl>(std::move(ssl), ssl_extended_socket_info_index,
                                                 handshake_callbacks);
    };
  }

  Ssl::HandshakerCapabilities capabilities() const override {
    // The default handshaker impl requires Envoy to handle all enumerated behaviors.
    return Ssl::HandshakerCapabilities{};
  }

  Ssl::SslCtxCb sslctxCb(Ssl::HandshakerFactoryContext&) const override {
    // The default handshaker impl doesn't additionally modify SSL_CTX.
    return nullptr;
  }

  static HandshakerFactory* getDefaultHandshakerFactory() {
    static HandshakerFactoryImpl default_handshaker_factory;
    return &default_handshaker_factory;
  }
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
