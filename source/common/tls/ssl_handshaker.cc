#include "source/common/tls/ssl_handshaker.h"

#include <algorithm>

#include "envoy/stats/scope.h"

#include "source/common/common/assert.h"
#include "source/common/common/empty_string.h"
#include "source/common/http/headers.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/context_impl.h"
#include "source/common/tls/utility.h"

using Envoy::Network::PostIoAction;

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

void ValidateResultCallbackImpl::onSslHandshakeCancelled() { extended_socket_info_.reset(); }

void ValidateResultCallbackImpl::onCertValidationResult(bool succeeded,
                                                        Ssl::ClientValidationStatus detailed_status,
                                                        const std::string& error_details,
                                                        uint8_t tls_alert) {
  if (!extended_socket_info_.has_value()) {
    return;
  }
  extended_socket_info_->setCertificateValidationStatus(detailed_status);
  extended_socket_info_->setCertificateValidationAlert(tls_alert);
  if (!error_details.empty()) {
    extended_socket_info_->setCertificateValidationError(error_details);
  }
  extended_socket_info_->onCertificateValidationCompleted(succeeded, true);
}

void CertificateSelectionCallbackImpl::onSslHandshakeCancelled() { extended_socket_info_.reset(); }

void CertificateSelectionCallbackImpl::onCertificateSelectionResult(
    absl::Span<const Ssl::SelectedCertificate> certificates) {
  if (!extended_socket_info_.has_value()) {
    return;
  }
  extended_socket_info_->onCertificateSelectionCompleted(certificates, true);
}

SslExtendedSocketInfoImpl::~SslExtendedSocketInfoImpl() {
  if (cert_validate_result_callback_.has_value()) {
    cert_validate_result_callback_->onSslHandshakeCancelled();
  }
  if (cert_selection_callback_.has_value()) {
    cert_selection_callback_->onSslHandshakeCancelled();
  }
}

void SslExtendedSocketInfoImpl::setCertificateValidationStatus(
    Envoy::Ssl::ClientValidationStatus validated) {
  certificate_validation_status_ = validated;
}

void SslExtendedSocketInfoImpl::setValidatedCertChain(std::vector<bssl::UniquePtr<X509>> chain) {
  ssl_handshaker_.setValidatedCertChain(std::move(chain));
}

Envoy::Ssl::ClientValidationStatus SslExtendedSocketInfoImpl::certificateValidationStatus() const {
  return certificate_validation_status_;
}

void SslExtendedSocketInfoImpl::onCertificateValidationCompleted(bool succeeded, bool async) {
  cert_validation_result_ =
      succeeded ? Ssl::ValidateStatus::Successful : Ssl::ValidateStatus::Failed;
  if (cert_validate_result_callback_.has_value()) {
    cert_validate_result_callback_.reset();
    // Resume handshake.
    if (async) {
      ssl_handshaker_.handshakeCallbacks()->onAsynchronousCertValidationComplete();
    }
  }
}

Ssl::ValidateResultCallbackPtr SslExtendedSocketInfoImpl::createValidateResultCallback() {
  auto callback = std::make_unique<ValidateResultCallbackImpl>(
      ssl_handshaker_.handshakeCallbacks()->connection().dispatcher(), *this);
  cert_validate_result_callback_ = *callback;
  cert_validation_result_ = Ssl::ValidateStatus::Pending;
  return callback;
}

namespace {

// Applies the per-certificate TLS parameters of `tls_context` to `ssl`. Returns false if that
// fails, which the server context's validation of the params at config load rules out.
bool applyTlsParams(const Ssl::TlsContext& tls_context, SSL* ssl) {
  if (!tls_context.tls_params_.has_value()) {
    return true;
  }
  if (absl::Status s = Utility::applyTlsParamsToSsl(*tls_context.tls_params_,
                                                    tls_context.provides_ciphers_and_curves_,
                                                    tls_context.provides_sigalgs_, ssl);
      !s.ok()) {
    IS_ENVOY_BUG(absl::StrCat("Failed to apply per-certificate tls_params: ", s.message()));
    return false;
  }
  return true;
}

} // namespace

void SslExtendedSocketInfoImpl::onCertificateSelectionCompleted(
    absl::Span<const Ssl::SelectedCertificate> certificates, bool async) {
  RELEASE_ASSERT(cert_selection_result_ == Ssl::CertificateSelectionStatus::Pending,
                 "onCertificateSelectionCompleted twice");
  cert_selection_result_ = applySelectedCertificates(certificates)
                               ? Ssl::CertificateSelectionStatus::Successful
                               : Ssl::CertificateSelectionStatus::Failed;
  if (cert_selection_callback_.has_value()) {
    cert_selection_callback_.reset();
    // Resume handshake.
    if (async) {
      ssl_handshaker_.handshakeCallbacks()->onAsynchronousCertificateSelectionComplete();
    }
  }
}

bool SslExtendedSocketInfoImpl::applySelectedCertificates(
    absl::Span<const Ssl::SelectedCertificate> certificates) {
  if (certificates.empty()) {
    return false;
  }
  SSL* ssl = ssl_handshaker_.ssl();
  // The certificates have the same per-certificate params, so those of the first apply.
  const Ssl::TlsContext& first = *certificates.front().tls_context;
  for (const Ssl::SelectedCertificate& certificate : certificates) {
    if (certificate.staple && certificate.tls_context->ocsp_response_ == nullptr) {
      IS_ENVOY_BUG("A TLS certificate without an OCSP response was selected to staple one");
      return false;
    }
  }

  const bool selection_v2 =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.tls_certificate_selection_v2");
  // With the runtime guard, whether the OCSP response is stapled is counted here, for any
  // certificate selector, in the stats of the context that the connection was created from, which
  // selected the certificates, as are the other handshake stats. Selectors only decide what to
  // staple.
  if (selection_v2 && SSL_is_server(ssl)) {
    if (auto* context = static_cast<ContextImpl*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
        context != nullptr) {
      ocsp_stats_ = &context->stats();
    }
  }

  // The TLS library selects from the certificates' credentials, if their context has them, which
  // is the only way to select from more than one. Without the runtime guard, a single certificate
  // is applied by switching to its SSL_CTX instead.
  if (certificates.size() > 1 ||
      (first.credential(certificates.front().staple) != nullptr && selection_v2)) {
    // The certificates must be of one server context, which owns their SSL_CTX objects, and have
    // the same per-certificate params, since those of the first apply whichever the TLS library
    // selects.
    ASSERT(std::all_of(certificates.begin(), certificates.end(),
                       [&first](const Ssl::SelectedCertificate& certificate) {
                         return SSL_CTX_get_app_data(certificate.tls_context->ssl_ctx_.get()) ==
                                    SSL_CTX_get_app_data(first.ssl_ctx_.get()) &&
                                certificate.tls_context->tls_params_ == first.tls_params_;
                       }),
           "TLS certificates of different contexts or per-certificate params were selected");
    std::vector<const SSL_CREDENTIAL*> credentials;
    for (const Ssl::SelectedCertificate& certificate : certificates) {
      const SSL_CREDENTIAL* credential = certificate.tls_context->credential(certificate.staple);
      if (credential == nullptr) {
        // The context's configuration, such as its signing algorithms, rules out credentials.
        ENVOY_LOG_PERIODIC_MISC(warn, std::chrono::seconds(10),
                                "Selected {} TLS certificates of a context that can only select "
                                "one, since it has no credentials",
                                certificates.size());
        return false;
      }
      credentials.push_back(credential);
    }
    // Switch to the first certificate's SSL_CTX, as without credentials, so that the settings of
    // its context apply. That includes its validation of client certificates, and the callbacks
    // that find the context through the SSL_CTX, such as the one for its session ticket keys.
    // This must be done before applying the per-certificate params, which it can reset.
    RELEASE_ASSERT(SSL_set_SSL_CTX(ssl, first.ssl_ctx_.get()) != nullptr, "");
    if (!applyTlsParams(first, ssl)) {
      return false;
    }
    // Clear the certificate and key that switching to the SSL_CTX sets, so that the TLS library
    // only selects from the credentials.
    SSL_certs_clear(ssl);
    for (const SSL_CREDENTIAL* credential : credentials) {
      // This only fails if the credential is incomplete, which buildCredentials() rules out, if
      // the handshake is done, or if allocation fails.
      if (!SSL_add1_credential(ssl, credential)) {
        IS_ENVOY_BUG(absl::StrCat("Failed to add a TLS credential to the connection: ",
                                  Utility::getLastCryptoError().value_or("unknown")));
        return false;
      }
    }
    // The selection is counted once the TLS library has selected a credential.
    pending_count_ = PendingCount::Credential;
    return true;
  }

  // Apply the selected context. This must be done before OCSP stapling below
  // since applying the context can remove the previously-set OCSP response.
  // This will only return NULL if memory allocation fails.
  RELEASE_ASSERT(SSL_set_SSL_CTX(ssl, first.ssl_ctx_.get()) != nullptr, "");
  // QUIC selects certs via ProofSource::GetProof(), not cert_cb, so tls_params_ never applies
  // there.
  if (!applyTlsParams(first, ssl)) {
    return false;
  }

  // Upstream client certificates, which are also selected here, have no counter.
  if (first.selected_counter_ != nullptr) {
    first.selected_counter_->inc();
  }

  if (certificates.front().staple) {
    // We avoid setting the OCSP response if the client didn't request it, but doing so is safe.
    // The response is present, as checked above.
    const std::vector<uint8_t>& resp_bytes = first.ocsp_response_->rawBytes();
    const int rc = SSL_set_ocsp_response(ssl, resp_bytes.data(), resp_bytes.size());
    RELEASE_ASSERT(rc != 0, "");
  }
  if (ocsp_stats_ != nullptr) {
    pending_count_ = PendingCount::SslCtx;
    ssl_ctx_staple_ = certificates.front().staple;
  }
  return true;
}

void SslExtendedSocketInfoImpl::onServerHandshakeProgress() {
  if (pending_count_ == PendingCount::None) {
    return;
  }
  SSL* ssl = ssl_handshaker_.ssl();
  bool stapled = ssl_ctx_staple_;
  if (pending_count_ == PendingCount::Credential) {
    // The selected credential is only available during the handshake.
    const SSL_CREDENTIAL* credential = SSL_get0_selected_credential(ssl);
    const Ssl::TlsContext* selected = Ssl::TlsContext::fromCredential(credential);
    if (selected == nullptr) {
      // The TLS library hasn't selected a credential yet.
      return;
    }
    credential_certificate_ = bssl::UpRef(selected->cert_chain_.get());
    if (selected->selected_counter_ != nullptr) {
      selected->selected_counter_->inc();
    }
    stapled = credential == selected->stapling_credential_.get();
  }
  pending_count_ = PendingCount::None;
  // The ClientHello's extensions, parsed by now, tell whether the client requested stapling. The
  // TLS library only sends the response to a client that did.
  if (ocsp_stats_ != nullptr && SSL_get_tlsext_status_type(ssl) == TLSEXT_STATUSTYPE_ocsp) {
    if (stapled) {
      ocsp_stats_->ocsp_staple_responses_.inc();
    } else {
      ocsp_stats_->ocsp_staple_omitted_.inc();
    }
  }
}

Ssl::CertificateSelectionCallbackPtr
SslExtendedSocketInfoImpl::createCertificateSelectionCallback() {
  auto callback = std::make_unique<CertificateSelectionCallbackImpl>(
      ssl_handshaker_.handshakeCallbacks()->connection().dispatcher(), *this);
  cert_selection_callback_ = *callback;
  cert_selection_result_ = Ssl::CertificateSelectionStatus::Pending;
  return callback;
}

SslHandshakerImpl::SslHandshakerImpl(bssl::UniquePtr<SSL> ssl, int ssl_extended_socket_info_index,
                                     Ssl::HandshakeCallbacks* handshake_callbacks)
    : ssl_(std::move(ssl)), handshake_callbacks_(handshake_callbacks),
      extended_socket_info_(*this) {
  SSL_set_ex_data(ssl_.get(), ssl_extended_socket_info_index, &(this->extended_socket_info_));
}

bool SslHandshakerImpl::peerCertificateValidated() const {
  return extended_socket_info_.certificateValidationStatus() ==
         Envoy::Ssl::ClientValidationStatus::Validated;
}

namespace {
bool sawBytesFromDownstream(SSL* ssl) {
  if (ssl == nullptr) {
    return false;
  }
  if (!SSL_is_server(ssl)) {
    return false;
  }
  auto* rbio = SSL_get_rbio(ssl);
  if (rbio == nullptr) {
    return false;
  }
  return BIO_number_read(rbio) > 0;
}
} // namespace

Network::PostIoAction SslHandshakerImpl::doHandshake() {
  ASSERT(state_ != Ssl::SocketState::HandshakeComplete && state_ != Ssl::SocketState::ShutdownSent);

  int rc = SSL_do_handshake(ssl());

  // On the server side, record the downstream handshake start the first time we actually consume
  // bytes from the wire, i.e. when the ClientHello has been received.
  if (sawBytesFromDownstream(ssl())) {
    handshake_callbacks_->connection().streamInfo().downstreamTiming().onDownstreamHandshakeStart(
        handshake_callbacks_->connection().dispatcher().timeSource());
  }

  if (rc == 1) {
    state_ = Ssl::SocketState::HandshakeComplete;
    handshake_callbacks_->onSuccess(ssl());

    // It's possible that we closed during the handshake callback.
    return handshake_callbacks_->connection().state() == Network::Connection::State::Open
               ? PostIoAction::KeepOpen
               : PostIoAction::Close;
  } else {
    int err = SSL_get_error(ssl(), rc);
    ENVOY_CONN_LOG(trace, "ssl error occurred while read: {}", handshake_callbacks_->connection(),
                   Utility::getErrorDescription(err));
    switch (err) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
      state_ = Ssl::SocketState::HandshakeWaitingForConnectionData;
      return PostIoAction::KeepOpen;
    case SSL_ERROR_PENDING_CERTIFICATE:
    case SSL_ERROR_WANT_PRIVATE_KEY_OPERATION:
    case SSL_ERROR_WANT_CERTIFICATE_VERIFY:
    case SSL_ERROR_WANT_X509_LOOKUP:
      state_ = Ssl::SocketState::HandshakeBlockedOnAsyncOperation;
      return PostIoAction::KeepOpen;
    default:
      handshake_callbacks_->onFailure();
      return PostIoAction::Close;
    }
  }
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
