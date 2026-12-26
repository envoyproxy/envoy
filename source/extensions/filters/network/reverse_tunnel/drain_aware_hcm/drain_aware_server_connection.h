#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "envoy/event/dispatcher.h"
#include "envoy/http/codec.h"
#include "envoy/network/connection.h"
#include "envoy/network/drain_decision.h"

#include "source/common/common/logger.h"
#include "source/common/network/drain_close_util.h"
#include "source/common/runtime/runtime_features.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ReverseTunnel {

// Interposes between the HTTP/2 server codec and the HCM's ServerConnectionCallbacks to observe a
// peer GOAWAY or a connection-level drain METADATA frame, which the default server path ignores
// (ConnectionManagerImpl::onGoAway is a no-op for servers and connection-level metadata is not
// treated as a drain signal). For reverse tunnels we treat either signal as "this tunnel is going
// away" and dial a replacement immediately, while the old tunnel serves in-flight streams until
// the peer's final GOAWAY closes it. All other callbacks are forwarded unchanged.
class DrainAwareServerConnectionCallbacks : public Http::ServerConnectionCallbacks,
                                            public Logger::Loggable<Logger::Id::filter> {
public:
  DrainAwareServerConnectionCallbacks(Http::ServerConnectionCallbacks& inner,
                                      std::function<void()> on_peer_drain)
      : inner_(inner), on_peer_drain_(std::move(on_peer_drain)) {}

  // Http::ServerConnectionCallbacks
  Http::RequestDecoder& newStream(Http::ResponseEncoder& response_encoder,
                                  bool is_internally_created = false) override {
    return inner_.newStream(response_encoder, is_internally_created);
  }
  bool onDrainRequested() override { return inner_.onDrainRequested(); }

  // Http::ConnectionCallbacks
  void onGoAway(Http::GoAwayErrorCode error_code) override {
    ENVOY_LOG(debug, "drain_aware_hcm: received peer GOAWAY (code={})",
              static_cast<int>(error_code));
    triggerPeerDrain();
    inner_.onGoAway(error_code);
  }
  void onSettings(Http::ReceivedSettings& settings) override { inner_.onSettings(settings); }
  void onMaxStreamsChanged(uint32_t num_streams) override {
    inner_.onMaxStreamsChanged(num_streams);
  }

  // Observes connection-level METADATA frames; if the drain marker is present, erases it and
  // triggers peer-drain handling before forwarding any remaining metadata to the inner callbacks.
  void onMetadata(Http::MetadataMapPtr&& metadata_map_ptr) override {
    if (Bootstrap::ReverseConnection::ReverseConnectionUtility::eraseDrainMetadata(
            *metadata_map_ptr)) {
      ENVOY_LOG(debug, "drain_aware_hcm: received peer drain metadata");
      triggerPeerDrain();
    }

    inner_.onMetadata(std::move(metadata_map_ptr));
  }

private:
  // Invokes the peer-drain callback at most once per connection.
  void triggerPeerDrain() {
    if (peer_drain_handled_ || !on_peer_drain_) {
      return;
    }

    peer_drain_handled_ = true;
    on_peer_drain_();
  }
  Http::ServerConnectionCallbacks& inner_;
  std::function<void()> on_peer_drain_;
  bool peer_drain_handled_{false};
};

// Per-connection drain schedule. Every delay is an offset from the start of the drain. A
// metadata_delay or shutdown_notice_delay of 0 skips that step, and both steps only run when the
// connection has an on_local_drain callback (a reverse tunnel with enable_drain_with_goaway). The
// METADATA frame is sent before the shutdown notice, and both before the final GOAWAY; config
// validation enforces that order. Build it with designated initializers so the fields cannot be
// swapped silently.
struct DrainDelayConfig {
  // Soft GOAWAY (shutdown notice) telling the peer to stop opening new streams on this tunnel.
  std::chrono::milliseconds shutdown_notice_delay;
  // METADATA frame carrying the drain marker to the peer.
  std::chrono::milliseconds metadata_delay;
  // Final GOAWAY. The jittered hcm_config.drain_timeout, drawn when the connection is created.
  // Only used when this wrapper detects a listener drain; when the HCM starts the drain itself
  // (e.g. max_connection_duration), the HCM's own drain timer sends the final GOAWAY.
  std::chrono::milliseconds goaway_delay;
};

// Wraps an Http::ServerConnection and drains it when the owning listener drains: a shutdown notice
// first, then a GOAWAY after drain_timeout. Drain is detected on a short timer. When the runtime
// feature "envoy.reloadable_features.use_connection_event_drain" is enabled, the drain decision is
// derived from the connection-level drain event delivered via Network::Connection::onDrain();
// otherwise it falls back to polling DrainDecision::drainClose() (which avoids calling
// addOnDrainCloseCb(), intentionally unsupported on PerFilterChainFactoryContextImpl).
class DrainAwareServerConnection : public Http::ServerConnection,
                                   public Network::ConnectionCallbacks,
                                   public Logger::Loggable<Logger::Id::filter> {
public:
  // `on_local_drain` requests a replacement for any local HTTP/2 drain, including connection
  // rotation, filter-chain updates and admin drains, unless the listener has stopped initiation.
  // With the listener-drain guard enabled, graceful admin drains stop initiation too.
  DrainAwareServerConnection(
      Http::ServerConnectionPtr inner, Network::Connection& connection,
      const Network::DrainDecision& drain_decision,
      Server::Configuration::ServerFactoryContext& server_context,
      const DrainDelayConfig drain_delay_config, std::function<void()> on_local_drain = nullptr,
      std::unique_ptr<DrainAwareServerConnectionCallbacks> callbacks_wrapper = nullptr,
      Network::DrainDirection drain_direction = Network::DrainDirection::All)
      : callbacks_wrapper_(std::move(callbacks_wrapper)), inner_(std::move(inner)),
        connection_(connection), drain_decision_(drain_decision), server_context_(server_context),
        drain_type_(Network::listenerDrainType(connection)),
        on_local_drain_(std::move(on_local_drain)), drain_direction_(drain_direction),
        drain_delay_config_(drain_delay_config) {
    ENVOY_LOG(debug, "drain_aware_hcm: created server connection wrapper, protocol={}",
              static_cast<int>(inner_->protocol()));
    // Observe connection-level drain notifications so onDrainCheckTimer() can react to them.
    connection_.addConnectionCallbacks(*this);
    drain_check_timer_ = connection_.dispatcher().createTimer([this]() { onDrainCheckTimer(); });
    drain_check_timer_->enableTimer(std::chrono::milliseconds(100));

    drain_connection_metadata_timer_ =
        createTimer([this]() { sendDrainMetadata(); }, drain_delay_config_.metadata_delay);
    drain_shutdown_notice_timer_ = createTimer([this]() { inner_->shutdownNotice(); },
                                               drain_delay_config_.shutdown_notice_delay);
    drain_goaway_timer_ = connection_.dispatcher().createTimer([this]() { goAway(); });
  }

  // `connection_` is guaranteed to outlive this wrapper: the wrapper is owned by
  // ConnectionManagerImpl::codec_, the connection manager is a read filter owned by the
  // connection's FilterManagerImpl, and that filter manager is a member of ConnectionImpl, which
  // is destroyed before its ConnectionImplBase subobject (where the callback list lives). The
  // codec is never reset before the connection is destroyed.
  ~DrainAwareServerConnection() override {
    connection_.removeConnectionCallbacks(*this);
    if (drain_check_timer_ != nullptr) {
      drain_check_timer_->disableTimer();
    }
  }

  Http::Status dispatch(Buffer::Instance& data) override { return inner_->dispatch(data); }
  void goAway() override {
    if (drain_goaway_sent_) {
      return;
    }

    drain_goaway_sent_ = true;
    inner_->goAway();
  }
  Http::Protocol protocol() override { return inner_->protocol(); }
  void shutdownNotice() override {
    if (local_drain_notified_) {
      return;
    }
    local_drain_notified_ = true;

    // The HCM calls this at the start of a graceful drain (e.g. max_connection_duration). For
    // reverse tunnels (on_local_drain_ set) we use it as the "tunnel draining" signal to dial a
    // replacement now, but SUPPRESS the immediate soft GOAWAY so the peer keeps using this tunnel
    // during the grace window; it is sent later at shutdown_notice_delay, if configured. The final
    // GOAWAY then migrates new requests to the established replacement while in-flight requests
    // finish here.
    if (!on_local_drain_) {
      return inner_->shutdownNotice();
    }

    on_local_drain_();
    schedule(drain_connection_metadata_timer_, drain_delay_config_.metadata_delay);
    schedule(drain_shutdown_notice_timer_, drain_delay_config_.shutdown_notice_delay);
  }
  bool wantsToWrite() override { return inner_->wantsToWrite(); }

  void onUnderlyingConnectionAboveWriteBufferHighWatermark() override {
    inner_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
  }

  void onUnderlyingConnectionBelowWriteBufferLowWatermark() override {
    inner_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
  }

  // Network::ConnectionCallbacks
  void onEvent(Network::ConnectionEvent event) override {
    if (event == Network::ConnectionEvent::LocalClose ||
        event == Network::ConnectionEvent::RemoteClose) {
      drain_check_timer_->disableTimer();
      if (drain_connection_metadata_timer_ != nullptr) {
        drain_connection_metadata_timer_->disableTimer();
      }
      if (drain_shutdown_notice_timer_ != nullptr) {
        drain_shutdown_notice_timer_->disableTimer();
      }
      drain_goaway_timer_->disableTimer();
    }
  }
  void onAboveWriteBufferHighWatermark() override {}
  void onBelowWriteBufferLowWatermark() override {}
  void onDrain(Network::ConnectionDrainEvent drain_event) override {
    if (!connection_drain_event_.has_value()) {
      connection_drain_event_ = drain_event;
    }
  }

private:
  // Returns true if the connection should begin draining (send GOAWAY).
  bool shouldDrainClose() {
    if (!use_connection_event_drain_) {
      const auto direction =
          Runtime::runtimeFeatureEnabled("envoy.reloadable_features.reverse_tunnel_listener_drain")
              ? drain_direction_
              : Network::DrainDirection::All;
      return drain_decision_.drainClose(direction);
    }

    return Network::shouldDrainClose(server_context_, drain_type_, connection_drain_event_);
  }

  void onDrainCheckTimer() {
    if (local_drain_notified_ || connection_.state() != Network::Connection::State::Open) {
      return;
    }
    if (shouldDrainClose()) {
      ENVOY_LOG(info, "drain_aware_hcm: drain detected, starting drain sequence");

      shutdownNotice();
      return drain_goaway_timer_->enableTimer(drain_delay_config_.goaway_delay);
    }
    drain_check_timer_->enableTimer(std::chrono::milliseconds(100));
  }

  void sendDrainMetadata() {
    inner_->encodeMetadata(
        Bootstrap::ReverseConnection::ReverseConnectionUtility::createDrainMetadata());
  }

  Event::TimerPtr createTimer(std::function<void()>&& callback, std::chrono::milliseconds delay) {
    return delay.count() && on_local_drain_
               ? connection_.dispatcher().createTimer(std::move(callback))
               : nullptr;
  }

  void schedule(Event::TimerPtr& timer, std::chrono::milliseconds delay) {
    if (!timer || !delay.count()) {
      return;
    }

    timer->enableTimer(delay);
  }

  // Declared before inner_ so the codec (which holds a reference to this wrapper) is destroyed
  // before the wrapper. Null when the peer-drain (GOAWAY or drain METADATA) re-dial path is
  // disabled.
  std::unique_ptr<DrainAwareServerConnectionCallbacks> callbacks_wrapper_;
  Http::ServerConnectionPtr inner_;
  Network::Connection& connection_;
  const Network::DrainDecision& drain_decision_;
  Server::Configuration::ServerFactoryContext& server_context_;
  // The drain type of the listener owning this connection, used to decide whether
  // /healthcheck/fail should drain-close it.
  const envoy::config::listener::v3::Listener::DrainType drain_type_{
      envoy::config::listener::v3::Listener::DEFAULT};
  // Set when the connection is notified of a drain sequence via onDrain().
  std::optional<Network::ConnectionDrainEvent> connection_drain_event_;
  // Latched when the wrapper is created so it is not re-read on every timer tick. See
  // shouldDrainClose().
  const bool use_connection_event_drain_{
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.use_connection_event_drain")};
  std::function<void()> on_local_drain_;
  const Network::DrainDirection drain_direction_;
  Event::TimerPtr drain_check_timer_;
  bool drain_goaway_sent_{false};
  bool local_drain_notified_{false};
  const DrainDelayConfig drain_delay_config_;
  Event::TimerPtr drain_connection_metadata_timer_;
  Event::TimerPtr drain_shutdown_notice_timer_;
  Event::TimerPtr drain_goaway_timer_;
};

} // namespace ReverseTunnel
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
