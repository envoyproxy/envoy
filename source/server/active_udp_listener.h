#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>

#include "envoy/network/connection_handler.h"
#include "envoy/network/filter.h"
#include "envoy/network/listen_socket.h"
#include "envoy/network/listener.h"

#include "source/common/network/hot_restart_drain_tracker.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/server/active_listener_base.h"

namespace Envoy {
namespace Server {

#define ALL_UDP_LISTENER_STATS(COUNTER) COUNTER(downstream_rx_datagram_dropped)

/**
 * Wrapper struct for UDP listener stats. @see stats_macros.h
 */
struct UdpListenerStats {
  ALL_UDP_LISTENER_STATS(GENERATE_COUNTER_STRUCT)
};

class ActiveUdpListenerBase : public ActiveListenerImplBase,
                              public Network::ConnectionHandler::ActiveUdpListener {
public:
  ActiveUdpListenerBase(uint32_t worker_index, uint32_t concurrency,
                        Network::UdpConnectionHandler& parent, Network::Socket& listen_socket,
                        Network::UdpListenerPtr&& listener, Network::ListenerConfig* config);
  ~ActiveUdpListenerBase() override;

  // Network::UdpListenerCallbacks
  void onData(Network::UdpRecvData&& data) final;
  uint32_t workerIndex() const final { return worker_index_; }
  void post(Network::UdpRecvData&& data) final;
  void onDatagramsDropped(uint32_t dropped) final {
    udp_stats_.downstream_rx_datagram_dropped_.add(dropped);
  }

  // ActiveListenerImplBase
  Network::Listener* listener() override { return udp_listener_.get(); }

protected:
  uint32_t destination(const Network::UdpRecvData& /*data*/) const override {
    // By default, route to the current worker.
    return worker_index_;
  }

  const uint32_t worker_index_;
  const uint32_t concurrency_;
  Network::UdpConnectionHandler& parent_;
  Network::Socket& listen_socket_;
  Network::UdpListenerPtr udp_listener_;
  UdpListenerStats udp_stats_;
  Network::UdpListenerWorkerRouter& udp_listener_worker_router_;
  std::optional<Network::HotRestartDrainTracker> hot_restart_drain_tracker_{std::in_place};
  // Set once the hot restart parent starts checking this listener for drain. Other workers read it
  // in post().
  std::atomic<bool> check_hot_restart_drain_{false};
};

/**
 * Wrapper for an active udp listener owned by this handler.
 */
class ActiveRawUdpListener : public ActiveUdpListenerBase,
                             public Network::UdpListenerFilterManager,
                             public Network::UdpReadFilterCallbacks,
                             Logger::Loggable<Logger::Id::conn_handler> {
public:
  ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                       Network::UdpConnectionHandler& parent,
                       Network::SocketSharedPtr listen_socket_ptr, Event::Dispatcher& dispatcher,
                       Network::ListenerConfig& config);
  ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                       Network::UdpConnectionHandler& parent, Network::Socket& listen_socket,
                       Network::SocketSharedPtr listen_socket_ptr, Event::Dispatcher& dispatcher,
                       Network::ListenerConfig& config);
  ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                       Network::UdpConnectionHandler& parent, Network::Socket& listen_socket,
                       Network::UdpListenerPtr&& listener, Network::ListenerConfig& config);

  // Network::UdpListenerCallbacks
  void onReadReady() override;
  void onWriteReady(const Network::Socket& socket) override;
  void onReceiveError(Api::IoError::IoErrorCode error_code) override;
  Network::UdpPacketWriter& udpPacketWriter() override { return *udp_packet_writer_; }
  size_t numPacketsExpectedPerEventLoop() const final {
    // TODO(mattklein123) change this to a reasonable number if needed.
    return Network::MAX_NUM_PACKETS_PER_EVENT_LOOP;
  }
  const Network::IoHandle::UdpSaveCmsgConfig& udpSaveCmsgConfig() const override {
    static const Network::IoHandle::UdpSaveCmsgConfig empty_config{};
    return empty_config;
  }

  // Network::UdpWorker
  void onDataWorker(Network::UdpRecvData&& data) override;

  // ActiveListenerImplBase
  // Once the child reads the socket, ours is closed and overload actions must leave it alone.
  void pauseListening() override {
    if (!udp_reading_stopped_) {
      udp_listener_->disable();
    }
  }
  void resumeListening() override {
    if (!udp_reading_stopped_) {
      udp_listener_->enable();
    }
  }
  void shutdownListener(const Network::ExtraShutdownListenerOptions& options) override {
    if (options.stop_udp_reading_) {
      // Keep the listener so packets queued by other workers are still forwarded to the child.
      // Closing our socket, which this worker owns with SO_REUSEPORT, takes it out of the group
      // even if the child did not inherit it.
      udp_listener_->disable();
      listen_socket_.close();
      udp_reading_stopped_ = true;
      return;
    }
    if (options.non_dispatched_udp_packet_handler_) {
      // Keep the listener alive during hot restart drain. Early termination requires forwarding
      // unknown sessions to the child; otherwise honor the handoff guard.
      if (options.check_hot_restart_drain_) {
        check_hot_restart_drain_ = true;
      }
      if (check_hot_restart_drain_ ||
          Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.udp_hot_restart_session_handoff")) {
        non_dispatched_udp_packet_handler_ = options.non_dispatched_udp_packet_handler_;
        if (check_hot_restart_drain_ && active_sessions_.empty() &&
            std::all_of(read_filters_.begin(), read_filters_.end(),
                        [](const auto& filter) { return filter->isDrained(); }) &&
            udp_packet_writer_->flush().ok()) {
          hot_restart_drain_tracker_.reset();
        }
      }
      return;
    }
    // The read filter should be deleted before the UDP listener is deleted.
    // The read filter refers to the UDP listener to send packets to downstream.
    // If the UDP listener is deleted before the read filter, the read filter may try to use it
    // after deletion.
    read_filters_.clear();
    udp_listener_.reset();
    // Without a listener, later drain checks cannot reach this one.
    hot_restart_drain_tracker_.reset();
  }
  // These two are unreachable because a config will be rejected if it configures both this listener
  // and any L4 filter chain.
  void updateListenerConfig(Network::ListenerConfig&) override {
    IS_ENVOY_BUG("unexpected call to updateListenerConfig");
  }
  void onFilterChainDraining(const std::list<const Network::FilterChain*>&) override {
    IS_ENVOY_BUG("unexpected call to onFilterChainDraining");
  }
  // Drain notifications are broadcast to every listener owned by the connection handler, UDP
  // listeners included, so these are reachable and must not be flagged as bugs. There is no
  // connection-level state to notify for a raw UDP listener, so they are no-ops. Note that this
  // differs from onFilterChainDraining() above, which is only invoked for listener types that
  // support filter chain removal.
  void onFilterChainDrainStart(const std::list<const Network::FilterChain*>&,
                               Network::ConnectionDrainEvent) override {}
  void onListenerDrainStart(Network::ConnectionDrainEvent) override {}

  // Network::UdpListenerFilterManager
  void addReadFilter(Network::UdpListenerReadFilterPtr&& filter) override;

  // Network::UdpReadFilterCallbacks
  Network::UdpListener& udpListener() override;
  Network::UdpHotRestartSessionHandlePtr
  registerHotRestartSession(const Network::Address::InstanceConstSharedPtr& local_address,
                            const Network::Address::InstanceConstSharedPtr& peer_address) override;

private:
  // Sessions a filter has registered on this worker. During a hot restart the parent keeps serving
  // these and forwards datagrams of any other 4-tuple to the child instance.
  absl::flat_hash_set<Network::UdpRecvData::LocalPeerAddresses> active_sessions_;
  // Destroying the filters unregisters their sessions, which touches active_sessions_ above.
  std::list<Network::UdpListenerReadFilterPtr> read_filters_;
  Network::UdpPacketWriterPtr udp_packet_writer_;
  bool udp_reading_stopped_{false};
  OptRef<Network::NonDispatchedUdpPacketHandler> non_dispatched_udp_packet_handler_;
};

} // namespace Server
} // namespace Envoy
