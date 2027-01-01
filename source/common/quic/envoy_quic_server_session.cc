#include "source/common/quic/envoy_quic_server_session.h"

#include <iterator>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include "envoy/event/dispatcher.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/http/session_idle_list_interface.h"
#include "source/common/quic/envoy_quic_connection_debug_visitor_factory_interface.h"
#include "source/common/quic/envoy_quic_server_connection.h"
#include "source/common/quic/envoy_quic_server_stream.h"
#include "source/common/quic/quic_filter_manager_connection_impl.h"
#include "source/common/quic/quic_server_transport_socket_factory.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tls/server_context_impl.h"

#include "quiche/quic/core/http/quic_server_initiated_spdy_stream.h"
#include "quiche/quic/core/quic_config.h"
#include "quiche/quic/core/quic_error_codes.h"
#include "quiche/quic/core/quic_stream.h"
#include "quiche/quic/core/quic_types.h"
#include "quiche/quic/core/quic_versions.h"

namespace Envoy {
namespace Quic {

namespace {
class EnvoyQuicConnectionContextListener : public quic::QuicConnectionContextListener {
public:
  EnvoyQuicConnectionContextListener(const ScopeTrackedObject* object, Event::ScopeTracker& tracker)
      : object_(object), tracker_(tracker) {}

private:
  void Activate() override { state_.emplace(object_, tracker_); }
  void Deactivate() override { state_.reset(); }

  const ScopeTrackedObject* object_;
  Event::ScopeTracker& tracker_;
  std::optional<ScopeTrackerScopeState> state_;
};
} // namespace

EnvoyQuicServerSession::EnvoyQuicServerSession(
    const quic::QuicConfig& config, const quic::ParsedQuicVersionVector& supported_versions,
    std::unique_ptr<EnvoyQuicServerConnection> connection, quic::QuicSession::Visitor* visitor,
    quic::QuicCryptoServerStream::Helper* helper, const quic::QuicCryptoServerConfig* crypto_config,
    quic::QuicCompressedCertsCache* compressed_certs_cache, Event::Dispatcher& dispatcher,
    uint32_t send_buffer_limit, QuicStatNames& quic_stat_names, Stats::Scope& listener_scope,
    EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
    std::unique_ptr<StreamInfo::StreamInfo>&& stream_info, QuicConnectionStats& connection_stats,
    EnvoyQuicConnectionDebugVisitorFactoryInterfaceOptRef debug_visitor_factory,
    Http::SessionIdleListInterface* session_idle_list)
    : quic::QuicServerSessionBase(config, supported_versions, connection.get(), visitor, helper,
                                  crypto_config, compressed_certs_cache),
      QuicFilterManagerConnectionImpl(*connection, connection->connection_id(), dispatcher,
                                      send_buffer_limit,
                                      std::make_shared<QuicSslConnectionInfo>(*this),
                                      std::move(stream_info), quic_stat_names, listener_scope),
      quic_connection_(std::move(connection)),
      crypto_server_stream_factory_(crypto_server_stream_factory),
      connection_stats_(connection_stats), session_idle_list_(session_idle_list) {
#ifdef ENVOY_ENABLE_HTTP_DATAGRAMS
  http_datagram_support_ = quic::HttpDatagramSupport::kRfc;
#endif
  // If a factory is available, create a debug visitor and attach it to the connection.
  if (debug_visitor_factory.has_value()) {
    debug_visitor_ =
        debug_visitor_factory->createQuicConnectionDebugVisitor(dispatcher, *this, streamInfo());
    quic_connection_->set_debug_visitor(debug_visitor_.get());
  }
  quic_connection_->set_context_listener(
      std::make_unique<EnvoyQuicConnectionContextListener>(this, dispatcher));
}

EnvoyQuicServerSession::~EnvoyQuicServerSession() {
  ASSERT(!quic_connection_->connected());
  // Session is destroyed, remove from idle list.
  MaybeRemoveSessionFromIdleList();
  QuicFilterManagerConnectionImpl::network_connection_ = nullptr;
}

#ifdef ENVOY_ENABLE_HTTP_DATAGRAMS
quic::WebTransportHttp3VersionSet
EnvoyQuicServerSession::LocallySupportedWebTransportVersions() const {
  if (!Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_support_web_transport")) {
    return {};
  }
  if (!http3_options_.has_value() || !http3_options_->allow_extended_connect()) {
    // WebTransport requires extended CONNECT, so only advertise it when extended CONNECT is
    // enabled.
    return {};
  }
  return quic::kDefaultSupportedWebTransportVersions;
}
#endif

absl::string_view EnvoyQuicServerSession::requestedServerName() const {
  return {GetCryptoStream()->crypto_negotiated_params().sni};
}

std::unique_ptr<quic::QuicCryptoServerStreamBase>
EnvoyQuicServerSession::CreateQuicCryptoServerStream(
    const quic::QuicCryptoServerConfig* crypto_config,
    quic::QuicCompressedCertsCache* compressed_certs_cache) {
  return crypto_server_stream_factory_.createEnvoyQuicCryptoServerStream(
      crypto_config, compressed_certs_cache, this, stream_helper(),
      makeOptRefFromPtr(position_.has_value() ? &position_->filter_chain_.transportSocketFactory()
                                              : nullptr),
      dispatcher());
}

quic::QuicSpdyStream* EnvoyQuicServerSession::CreateIncomingStream(quic::QuicStreamId id) {
  if (!ShouldCreateIncomingStream(id)) {
    return nullptr;
  }
  if (deferred_close_type_.has_value()) {
    // The connection is about to close, so no request may start.
    return nullptr;
  }
  if (!codec_stats_.has_value() || !http3_options_.has_value()) {
    ENVOY_BUG(false,
              fmt::format(
                  "Quic session {} attempts to create stream {} before HCM filter is initialized.",
                  this->id(), id));
    return nullptr;
  }
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_fix_goaway_loadshed_point")) {
    if (should_send_go_away_and_close_on_dispatch_ != nullptr &&
        should_send_go_away_and_close_on_dispatch_->shouldShedLoad()) {
      connection()->CloseConnection(quic::QUIC_PEER_GOING_AWAY, "Server overloaded",
                                    quic::ConnectionCloseBehavior::SEND_CONNECTION_CLOSE_PACKET);
      return nullptr;
    } else if (should_send_go_away_on_dispatch_ != nullptr && !h3_go_away_sent_ &&
               should_send_go_away_on_dispatch_->shouldShedLoad()) {
      SendHttp3GoAway(quic::QUIC_PEER_GOING_AWAY, "Server overloaded");
      h3_go_away_sent_ = true;
      codec_stats_->goaway_sent_.inc();
    }
  }
  if (!zero_rtt_event_raised_ && !connection()->IsHandshakeComplete() &&
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_network_filter_handshake_events")) {
    // A request stream before the handshake completes carries early data. Let network filters
    // act on the connection before the first early request reaches HCM.
    zero_rtt_event_raised_ = true;
    raiseConnectionEvent(Network::ConnectionEvent::ConnectedZeroRtt);
    if (!connection()->connected()) {
      return nullptr;
    }
  }
  auto stream = new EnvoyQuicServerStream(id, this, quic::BIDIRECTIONAL, codec_stats_.value(),
                                          http3_options_.value(), headers_with_underscores_action_);
  ActivateStream(absl::WrapUnique(stream));
  if (aboveHighWatermark()) {
    stream->runHighWatermarkCallbacks();
  }
#ifdef ENVOY_ENABLE_HTTP_DATAGRAMS
  // On a WebTransport-capable session an incoming bidirectional stream may turn out to be a
  // WebTransport data stream (first frame WEBTRANSPORT_STREAM) rather than an HTTP request. Defer
  // setting up the request decoder until real request headers arrive
  // (EnvoyQuicServerStream::OnInitialHeadersComplete); data streams never reach there and so never
  // become HCM streams, which would otherwise dangle during connection teardown. Non-WebTransport
  // sessions keep the original eager behavior.
  if (SupportsWebTransport()) {
    return stream;
  }
#endif
  setUpRequestDecoder(*stream);
  return stream;
}

quic::QuicSpdyStream* EnvoyQuicServerSession::CreateOutgoingBidirectionalStream() {
#ifdef ENVOY_ENABLE_HTTP_DATAGRAMS
  // This virtual is protected, and on a server session QUICHE only calls it from
  // CreateOutgoingBidirectionalWebTransportStream().
  if (SupportsWebTransport()) {
    // The caller does not consult ShouldCreateOutgoingBidirectionalStream(), so check it here to
    // honor stream credit. Returning nullptr makes the bridge reset the paired upstream stream.
    if (!ShouldCreateOutgoingBidirectionalStream()) {
      ENVOY_LOG(debug, "Cannot create an outgoing WebTransport bidirectional stream.");
      return nullptr;
    }
    auto* stream = new quic::QuicServerInitiatedSpdyStream(GetNextOutgoingBidirectionalStreamId(),
                                                           this, quic::BIDIRECTIONAL);
    ActivateStream(absl::WrapUnique(stream));
    return stream;
  }
#endif
  IS_ENVOY_BUG("Unexpected disallowed server initiated stream");
  return nullptr;
}

void EnvoyQuicServerSession::setUpRequestDecoder(EnvoyQuicServerStream& stream) {
  ASSERT(http_connection_callbacks_ != nullptr);
  Http::RequestDecoder& decoder = http_connection_callbacks_->newStream(stream);
  stream.setRequestDecoder(decoder);
}

void EnvoyQuicServerSession::OnConnectionClosed(const quic::QuicConnectionCloseFrame& frame,
                                                quic::ConnectionCloseSource source) {
  quic::QuicServerSessionBase::OnConnectionClosed(frame, source);
  MaybeRemoveSessionFromIdleList();
  if (source == quic::ConnectionCloseSource::FROM_SELF) {
    setLocalCloseReason(frame.error_details);
  }
  onConnectionCloseEvent(frame, source, version());
  if (position_.has_value()) {
    // Remove this connection from the map.
    std::list<std::reference_wrapper<Network::Connection>>& connections =
        position_->connection_map_[&position_->filter_chain_];
    connections.erase(position_->iterator_);
    if (connections.empty()) {
      // Remove the whole entry if this is the last connection using this filter chain.
      position_->connection_map_.erase(&position_->filter_chain_);
    }
    position_.reset();
  }
  on_connection_closed_called_ = true;
}

void EnvoyQuicServerSession::Initialize() {
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_enable_reset_ssl_after_handshake")) {
    enable_reset_ssl_after_handshake();
    reset_ssl_after_handshake_enabled_ = true;
  }
  quic::QuicServerSessionBase::Initialize();

  initialized_ = true;
  MaybeAddSessionToIdleList();
  quic_connection_->setEnvoyConnection(*this, *this);
}

void EnvoyQuicServerSession::OnCanWrite() {
  uint64_t old_bytes_to_send = bytesToSend();
  quic::QuicServerSessionBase::OnCanWrite();
  // Do not update delay close timer according to connection level packet egress because that is
  // equivalent to TCP transport layer egress. But only do so if the session gets chance to write.
  const bool has_sent_any_data = bytesToSend() != old_bytes_to_send;
  maybeUpdateDelayCloseTimer(has_sent_any_data);
}

bool EnvoyQuicServerSession::hasDataToWrite() { return HasDataToWrite(); }

const quic::QuicConnection* EnvoyQuicServerSession::quicConnection() const {
  return initialized_ ? connection() : nullptr;
}

quic::QuicConnection* EnvoyQuicServerSession::quicConnection() {
  return initialized_ ? connection() : nullptr;
}

void EnvoyQuicServerSession::OnTlsHandshakeComplete() {
  quic::QuicServerSessionBase::OnTlsHandshakeComplete();
  if (reset_ssl_after_handshake_enabled_) {
    // The SSL object is released once the peer acknowledges handshake completion; cache the
    // presented peer certificate chain (if any) while it is still available.
    quic_ssl_info_->cachePeerCertificateChain();
  }
  logTlsHandshake();
  streamInfo().downstreamTiming().onDownstreamHandshakeComplete(dispatcher_.timeSource());
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_network_filter_handshake_events")) {
    raiseConnectionEvent(Network::ConnectionEvent::Connected);
    return;
  }
  // quiche keeps finishing the handshake after this returns, which must not run on a closed
  // connection. A close from a Connected callback runs later in this loop iteration instead.
  defer_close_ = true;
  raiseConnectionEvent(Network::ConnectionEvent::Connected);
  defer_close_ = false;
  if (deferred_close_type_.has_value()) {
    deferred_close_cb_ = dispatcher_.createSchedulableCallback([this]() {
      const Network::ConnectionCloseType type = deferred_close_type_.value();
      deferred_close_type_ = std::nullopt;
      if (state() == Network::Connection::State::Open) {
        close(type);
      }
    });
    deferred_close_cb_->scheduleCallbackCurrentIteration();
  }
}

void EnvoyQuicServerSession::logTlsHandshake() {
  if (!position_.has_value() ||
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_tls_handshake_stats")) {
    return;
  }
  // The SSL object is only released after the peer acknowledges handshake completion.
  SSL* ssl = GetCryptoStream()->GetSsl();
  ASSERT(ssl != nullptr);
  // The transport socket factory of a QUIC filter chain is always a
  // QuicServerTransportSocketFactory. Its server context is created on the listener's stats scope,
  // like the one of a TCP TLS filter chain, so the handshake stats land in the same place. The
  // context may have been replaced by an SDS update since the handshake started; both contexts
  // share that scope.
  const Ssl::ServerContextSharedPtr context = static_cast<const QuicServerTransportSocketFactory&>(
                                                  position_->filter_chain_.transportSocketFactory())
                                                  .sslCtx();
  // The replacement is null if the update found the TLS config not ready, e.g. a validation
  // context update that follows a rejected certificate update.
  if (context == nullptr) {
    return;
  }
  static_cast<const Extensions::TransportSockets::Tls::ServerContextImpl&>(*context).logHandshake(
      ssl);
}

void EnvoyQuicServerSession::OnRstStream(const quic::QuicRstStreamFrame& frame) {
  QuicServerSessionBase::OnRstStream(frame);
  incrementSentQuicResetStreamErrorStats(frame.error(),
                                         /*from_self*/ false, /*is_upstream*/ false);
}

void EnvoyQuicServerSession::setHttp3Options(
    const envoy::config::core::v3::Http3ProtocolOptions& http3_options) {
  QuicFilterManagerConnectionImpl::setHttp3Options(http3_options);
  if (http3_options_->has_quic_protocol_options() &&
      http3_options_->quic_protocol_options().has_connection_keepalive()) {
    const uint64_t initial_interval = PROTOBUF_GET_MS_OR_DEFAULT(
        http3_options_->quic_protocol_options().connection_keepalive(), initial_interval, 0);
    const uint64_t max_interval =
        PROTOBUF_GET_MS_OR_DEFAULT(http3_options_->quic_protocol_options().connection_keepalive(),
                                   max_interval, quic::kPingTimeoutSecs * 1000);
    if (max_interval != 0) {
      if (initial_interval > 0) {
        connection()->set_keep_alive_ping_timeout(
            quic::QuicTime::Delta::FromMilliseconds(max_interval));
        connection()->set_initial_retransmittable_on_wire_timeout(
            quic::QuicTime::Delta::FromMilliseconds(initial_interval));
      }
    }
  }
  if (http3_options.has_quic_protocol_options()) {
    const uint64_t memory_reduction_timeout_ms = PROTOBUF_GET_MS_OR_DEFAULT(
        http3_options.quic_protocol_options(), memory_reduction_timeout, 0);
    if (memory_reduction_timeout_ms > 0) {
      connection()->SetMemoryReductionTimeout(
          quic::QuicTime::Delta::FromMilliseconds(memory_reduction_timeout_ms));
    }
  }
  set_allow_extended_connect(http3_options_->allow_extended_connect());
  if (http3_options_->disable_qpack()) {
    DisableHuffmanEncoding();
    DisableCookieCrumbling();
    set_qpack_maximum_dynamic_table_capacity(0);
  }
}

void EnvoyQuicServerSession::storeConnectionMapPosition(FilterChainToConnectionMap& connection_map,
                                                        const Network::FilterChain& filter_chain,
                                                        ConnectionMapIter position) {
  position_.emplace(connection_map, filter_chain, position);
}

void EnvoyQuicServerSession::setClientCertificateValidated(
    const std::vector<bssl::UniquePtr<X509>>& validated_chain) {
  quic_ssl_info_->onCertValidated(validated_chain);
}

quic::QuicSSLConfig EnvoyQuicServerSession::GetSSLConfig() const {
  quic::QuicSSLConfig config = quic::QuicServerSessionBase::GetSSLConfig();
  if (position_.has_value()) {
    const auto& transport_socket_factory = dynamic_cast<const QuicServerTransportSocketFactory&>(
        position_->filter_chain_.transportSocketFactory());
    if (transport_socket_factory.requiresClientCertificate()) {
      config.client_cert_mode = quic::ClientCertMode::kRequire;
    } else if (transport_socket_factory.clientCertificateValidationConfigured() &&
               Runtime::runtimeFeatureEnabled(
                   "envoy.reloadable_features.quic_mtls_server_enabled")) {
      // Request but do not require a client certificate when a validation context is configured
      // without `require_client_certificate`, matching the TCP TLS behavior. The required path is
      // gated at config time, so this optional path is gated by the runtime guard here.
      config.client_cert_mode = quic::ClientCertMode::kRequest;
    } else {
      config.client_cert_mode = quic::ClientCertMode::kNone;
    }
    config.early_data_enabled = transport_socket_factory.earlyDataEnabled();
    config.disable_ticket_support = !transport_socket_factory.resumptionEnabled();
  } else {
    config.early_data_enabled = true;
    config.client_cert_mode = quic::ClientCertMode::kNone;
    config.disable_ticket_support = false;
  }
  return config;
}

void EnvoyQuicServerSession::ProcessUdpPacket(const quic::QuicSocketAddress& self_address,
                                              const quic::QuicSocketAddress& peer_address,
                                              const quic::QuicReceivedPacket& packet) {
  // The first packet processed by the server session carries the client's initial ClientHello,
  // so record its arrival as the downstream handshake start. The setter only keeps the first
  // value, so subsequent packets don't overwrite it.
  streamInfo().downstreamTiming().onDownstreamHandshakeStart(dispatcher_.timeSource());

  // If L4 filters causes the connection to be closed early during initialization, now
  // is the time to actually close the connection.
  maybeHandleCloseDuringInitialize();

  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.http3_fix_goaway_loadshed_point")) {
    if (should_send_go_away_and_close_on_dispatch_ != nullptr &&
        should_send_go_away_and_close_on_dispatch_->shouldShedLoad()) {
      ENVOY_LOG_EVERY_POW_2(info, "EnvoyQuicServerSession::ProcessUdpPacket: "
                                  "sending GOAWAY and close on dispatch");
      SendHttp3GoAway(quic::QUIC_PEER_GOING_AWAY, "Server overloaded");
      closeConnectionImmediately();
    } else if (should_send_go_away_on_dispatch_ != nullptr &&
               should_send_go_away_on_dispatch_->shouldShedLoad() && !h3_go_away_sent_) {
      ENVOY_LOG_EVERY_POW_2(info, "EnvoyQuicServerSession::ProcessUdpPacket: "
                                  "sending GOAWAY on dispatch");
      SendHttp3GoAway(quic::QUIC_PEER_GOING_AWAY, "Server overloaded");
      h3_go_away_sent_ = true;
    }
  }

  quic::QuicServerSessionBase::ProcessUdpPacket(self_address, peer_address, packet);
  if (connection()->expected_server_preferred_address().IsInitialized() &&
      self_address == connection()->expected_server_preferred_address()) {
    connection_stats_.num_packets_rx_on_preferred_address_.inc();
  }
  maybeApplyDelayedClose();
}

std::vector<absl::string_view>::const_iterator
EnvoyQuicServerSession::SelectAlpn(const std::vector<absl::string_view>& alpns) const {
  if (!position_.has_value()) {
    return quic::QuicServerSessionBase::SelectAlpn(alpns);
  }
  const std::vector<absl::string_view>& configured_alpns =
      dynamic_cast<const QuicServerTransportSocketFactory&>(
          position_->filter_chain_.transportSocketFactory())
          .supportedAlpnProtocols();
  if (configured_alpns.empty()) {
    return quic::QuicServerSessionBase::SelectAlpn(alpns);
  }

  for (absl::string_view configured_alpn : configured_alpns) {
    auto it = absl::c_find(alpns, configured_alpn);
    if (it != alpns.end()) {
      return it;
    }
  }
  return alpns.end();
}

void EnvoyQuicServerSession::ActivateStream(std::unique_ptr<quic::QuicStream> stream) {
  bool streams_was_empty = !HasActiveRequestStreams();
  QuicServerSessionBase::ActivateStream(std::move(stream));
  if (streams_was_empty && HasActiveRequestStreams()) {
    MaybeRemoveSessionFromIdleList();
  }
}

void EnvoyQuicServerSession::OnStreamClosed(quic::QuicStreamId id) {
  bool streams_was_empty = !HasActiveRequestStreams();

  QuicServerSessionBase::OnStreamClosed(id);
  if (on_connection_closed_called_) {
    return;
  }

  if (!streams_was_empty && !HasActiveRequestStreams()) {
    OnLastActiveStreamClosed();
  }
}

// NOLINTNEXTLINE(readability-identifier-naming)
void EnvoyQuicServerSession::TerminateIdleSession() {
  ENVOY_BUG(!on_connection_closed_called_,
            "TerminateIdleSession called after session on close called.");
  connection()->CloseConnection(quic::QUIC_NETWORK_IDLE_TIMEOUT, "Server overload",
                                quic::ConnectionCloseBehavior::SEND_CONNECTION_CLOSE_PACKET);
}

// NOLINTNEXTLINE(readability-identifier-naming)
void EnvoyQuicServerSession::OnLastActiveStreamClosed() { MaybeAddSessionToIdleList(); }

// NOLINTNEXTLINE(readability-identifier-naming)
void EnvoyQuicServerSession::MaybeAddSessionToIdleList() {
  if (session_idle_list_ == nullptr || is_in_idle_list_) {
    return;
  }
  is_in_idle_list_ = true;
  session_idle_list_->AddSession(*this);
}

// NOLINTNEXTLINE(readability-identifier-naming)
void EnvoyQuicServerSession::MaybeRemoveSessionFromIdleList() {
  if (session_idle_list_ == nullptr || !is_in_idle_list_) {
    return;
  }
  is_in_idle_list_ = false;
  session_idle_list_->RemoveSession(*this);
}

} // namespace Quic
} // namespace Envoy
