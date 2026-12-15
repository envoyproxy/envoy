#include "source/common/quic/envoy_tls_server_handshaker.h"

#include "source/common/common/macros.h"
#include "source/common/quic/envoy_quic_downstream_cert_verifier.h"
#include "source/common/quic/envoy_quic_proof_verifier.h"
#include "source/common/quic/envoy_quic_server_session.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/ja3_fingerprint.h"
#include "source/common/tls/ja4_fingerprint.h"

#include "absl/types/span.h"

namespace Envoy {
namespace Quic {

EnvoyTlsServerHandshaker::EnvoyTlsServerHandshaker(
    quic::QuicSession* session, const quic::QuicCryptoServerConfig* crypto_config,
    Ssl::ServerContextSharedPtr pinned_ssl_ctx, bool disable_resumption, bool scope_resumption,
    bool enable_ja3_fingerprinting, bool enable_ja4_fingerprinting)
    : TlsServerHandshaker(session, crypto_config), pinned_ssl_ctx_(std::move(pinned_ssl_ctx)),
      enable_ja3_fingerprinting_(enable_ja3_fingerprinting),
      enable_ja4_fingerprinting_(enable_ja4_fingerprinting) {
  SSL_set_ex_data(ssl(), handshakerExDataIndex(), this);
  bool refuse_resumption = disable_resumption;
  if (scope_resumption) {
    // The pinned server context is null until the downstream secrets are loaded, and its session
    // context id is empty for a dynamic certificate selector. Resumption cannot be scoped in either
    // case, so refuse it and force a full handshake that re-validates the client certificate.
    auto* context = pinnedServerContext();
    const absl::Span<const uint8_t> session_context_id =
        context != nullptr ? context->sessionContextId() : absl::Span<const uint8_t>();
    if (session_context_id.empty()) {
      refuse_resumption = true;
    } else {
      // Bind resumption to the matched configuration so a resumed session cannot reuse the client
      // certificate verdict from a different configuration. This mirrors the TCP TLS session id
      // context, set per connection because QUIC shares one `SSL_CTX` per listener.
      const int rc =
          SSL_set_session_id_context(ssl(), session_context_id.data(), session_context_id.size());
      RELEASE_ASSERT(rc == 1, "Failed to set the QUIC session id context.");
    }
  }
  if (refuse_resumption) {
    DisableResumption();
  }
}

int EnvoyTlsServerHandshaker::handshakerExDataIndex() {
  CONSTRUCT_ON_FIRST_USE(int, []() -> int {
    int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    RELEASE_ASSERT(index >= 0, "Failed to allocate SSL ex_data index for handshaker");
    return index;
  }());
}

EnvoyTlsServerHandshaker* EnvoyTlsServerHandshaker::handshakerFromSsl(const SSL* ssl) {
  auto* handshaker =
      static_cast<EnvoyTlsServerHandshaker*>(SSL_get_ex_data(ssl, handshakerExDataIndex()));
  ASSERT(handshaker == nullptr || dynamic_cast<EnvoyTlsServerHandshaker*>(handshaker) != nullptr);
  return handshaker;
}

int EnvoyTlsServerHandshaker::ticketKeyCallback(SSL* ssl, uint8_t* key_name, uint8_t* iv,
                                                EVP_CIPHER_CTX* ctx, HMAC_CTX* hmac_ctx,
                                                int encrypt) {
  auto* handshaker = handshakerFromSsl(ssl);
  if (handshaker == nullptr || handshaker->pinnedServerContext() == nullptr) {
    return 0;
  }
  return handshaker->pinnedServerContext()->sessionTicketProcess(ssl, key_name, iv, ctx, hmac_ctx,
                                                                 encrypt);
}

void EnvoyTlsServerHandshaker::keylogCallback(const SSL* ssl, const char* line) {
  auto* handshaker = handshakerFromSsl(ssl);
  if (handshaker == nullptr || handshaker->pinnedServerContext() == nullptr) {
    return;
  }
  ASSERT(dynamic_cast<EnvoyQuicServerSession*>(handshaker->session()) != nullptr);
  const auto& info =
      static_cast<EnvoyQuicServerSession*>(handshaker->session())->connectionInfoProvider();
  handshaker->pinnedServerContext()->maybeWriteKeyLog(line, info.localAddress().get(),
                                                      info.remoteAddress().get());
}

ssl_select_cert_result_t
EnvoyTlsServerHandshaker::EarlySelectCertCallback(const SSL_CLIENT_HELLO* client_hello) {
  if (!client_hello_fingerprinted_ && (enable_ja3_fingerprinting_ || enable_ja4_fingerprinting_)) {
    client_hello_fingerprinted_ = true;
    ASSERT(dynamic_cast<EnvoyQuicServerSession*>(session()) != nullptr);
    Network::ConnectionInfoSetter& info =
        static_cast<EnvoyQuicServerSession*>(session())->connectionInfoSetter();
    if (enable_ja3_fingerprinting_) {
      using Extensions::TransportSockets::Tls::JA3Fingerprinter;
      info.setJA3Hash(JA3Fingerprinter::hash(JA3Fingerprinter::create(client_hello)));
    }
    if (enable_ja4_fingerprinting_) {
      using Extensions::TransportSockets::Tls::JA4Fingerprinter;
      info.setJA4Hash(JA4Fingerprinter::create(client_hello, JA4Fingerprinter::Protocol::QUIC));
    }
  }
  return TlsServerHandshaker::EarlySelectCertCallback(client_hello);
}

quic::QuicAsyncStatus EnvoyTlsServerHandshaker::VerifyCertChain(
    const std::vector<absl::string_view>& certs, std::string* error_details,
    std::unique_ptr<quic::ProofVerifyDetails>* details, uint8_t* out_alert,
    std::unique_ptr<quic::ProofVerifierCallback> /*callback*/) {
  if (!Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_mtls_server_enabled")) {
    *error_details = "QUIC mTLS server validation is disabled by runtime guard "
                     "envoy.reloadable_features.quic_mtls_server_enabled";
    *details = std::make_unique<CertVerifyResult>(false);
    return quic::QUIC_FAILURE;
  }
  auto* context = pinnedServerContext();
  if (context == nullptr) {
    *error_details = "server SSL context not available because secrets are not loaded";
    *details = std::make_unique<CertVerifyResult>(false);
    return quic::QUIC_FAILURE;
  }
  bool cert_validated = false;
  const quic::QuicAsyncStatus status = verifyQuicClientCertChain(
      certs, *context, error_details, details, out_alert, &cert_validated);
  if (cert_validated) {
    ASSERT(dynamic_cast<EnvoyQuicServerSession*>(session()) != nullptr);
    ASSERT(dynamic_cast<const CertVerifyResult*>(details->get()) != nullptr);
    static_cast<EnvoyQuicServerSession*>(session())->setClientCertificateValidated(
        static_cast<const CertVerifyResult&>(**details).validatedChain());
  }
  return status;
}

} // namespace Quic
} // namespace Envoy
