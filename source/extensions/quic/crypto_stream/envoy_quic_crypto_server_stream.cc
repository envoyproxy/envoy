#include "source/extensions/quic/crypto_stream/envoy_quic_crypto_server_stream.h"

#include "source/common/common/assert.h"
#include "source/common/quic/envoy_tls_server_handshaker.h"
#include "source/common/quic/quic_server_transport_socket_factory.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/server_context_impl.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Quic {

namespace {

// Applies the matched filter chain's TLS parameters before the stream reads the ClientHello.
std::unique_ptr<quic::QuicCryptoServerStreamBase>
applyTlsParams(std::unique_ptr<quic::QuicCryptoServerStreamBase> stream,
               const QuicServerTransportSocketFactory& factory) {
  if (!Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_apply_tls_params")) {
    return stream;
  }
  const absl::Status status = factory.applyTlsParams(stream->GetSsl());
  ENVOY_BUG(status.ok(), absl::StrCat("QUIC TLS parameters not applied: ", status.message()));
  return stream;
}

} // namespace

std::unique_ptr<quic::QuicCryptoServerStreamBase>
EnvoyQuicCryptoServerStreamFactoryImpl::createEnvoyQuicCryptoServerStream(
    const quic::QuicCryptoServerConfig* crypto_config,
    quic::QuicCompressedCertsCache* compressed_certs_cache, quic::QuicSession* session,
    quic::QuicCryptoServerStreamBase::Helper* helper,
    OptRef<const Network::DownstreamTransportSocketFactory> transport_socket_factory,
    // Though this extension doesn't use the dispatcher parameter, it might be used by
    // downstreams. Do not remove it.
    Envoy::Event::Dispatcher& /*dispatcher*/) {

  const bool ticket_support =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_session_ticket_support");
  const bool keylog_support =
      Runtime::runtimeFeatureEnabled("envoy.restart_features.quic_keylog_support");
  if (!transport_socket_factory.has_value()) {
    return quic::CreateCryptoServerStream(crypto_config, compressed_certs_cache, session, helper);
  }

  auto& factory = static_cast<const QuicServerTransportSocketFactory&>(*transport_socket_factory);
  // The Envoy handshaker validates the downstream client certificate against the matched filter
  // chain's context, so it is used whenever the chain requires or validates a client certificate.
  const bool validates_client_cert =
      factory.requiresClientCertificate() || factory.clientCertificateValidationConfigured();
  // The Envoy handshaker also fingerprints the ClientHello.
  const bool fingerprints_client_hello =
      factory.ja3FingerprintingEnabled() || factory.ja4FingerprintingEnabled();
  if (!ticket_support && !keylog_support && !validates_client_cert && !fingerprints_client_hello) {
    return applyTlsParams(
        quic::CreateCryptoServerStream(crypto_config, compressed_certs_cache, session, helper),
        factory);
  }

  Ssl::ServerContextSharedPtr pinned_ssl_ctx = factory.sslCtx();
  bool disable_resumption = false;
  if (ticket_support) {
    const auto ticket_config = factory.getSessionTicketConfig();
    // Also check the pinned context for keys: the factory is shared across
    // workers and the config snapshot may reflect an SDS update before
    // ssl_ctx_ is swapped on the main thread. Checking the same instance the
    // handshaker pins guards against that window. The factory always creates
    // ServerContextImpl, so the downcast is safe for non-null contexts.
    auto* server_ctx =
        static_cast<Extensions::TransportSockets::Tls::ServerContextImpl*>(pinned_ssl_ctx.get());
    disable_resumption = !ticket_config.has_keys || ticket_config.disable_stateless_resumption ||
                         ticket_config.handles_session_resumption || server_ctx == nullptr ||
                         !server_ctx->hasSessionTicketKeys();
  }

  // Fingerprinting only reads the ClientHello, so when it is the only reason to use the Envoy
  // handshaker, resumption is left as the default handshaker leaves it.
  const bool scope_resumption = ticket_support || keylog_support || validates_client_cert;
  return applyTlsParams(std::make_unique<EnvoyTlsServerHandshaker>(
                            session, crypto_config, std::move(pinned_ssl_ctx), disable_resumption,
                            scope_resumption, factory.ja3FingerprintingEnabled(),
                            factory.ja4FingerprintingEnabled()),
                        factory);
}

REGISTER_FACTORY(EnvoyQuicCryptoServerStreamFactoryImpl,
                 EnvoyQuicCryptoServerStreamFactoryInterface);

} // namespace Quic
} // namespace Envoy
