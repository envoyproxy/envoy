#include "source/server/active_udp_listener.h"

#include <algorithm>
#include <functional>

#include "envoy/network/exception.h"
#include "envoy/server/listener_manager.h"
#include "envoy/stats/scope.h"

#include "source/common/network/udp_listener_impl.h"
#include "source/common/network/utility.h"

#include "spdlog/spdlog.h"

namespace Envoy {
namespace Server {
namespace {
class UdpHotRestartSessionHandleImpl : public Network::UdpHotRestartSessionHandle {
public:
  explicit UdpHotRestartSessionHandleImpl(std::function<void()> on_destroy)
      : on_destroy_(std::move(on_destroy)) {}
  ~UdpHotRestartSessionHandleImpl() override { on_destroy_(); }

private:
  const std::function<void()> on_destroy_;
};
} // namespace

ActiveUdpListenerBase::ActiveUdpListenerBase(uint32_t worker_index, uint32_t concurrency,
                                             Network::UdpConnectionHandler& parent,
                                             Network::Socket& listen_socket,
                                             Network::UdpListenerPtr&& listener,
                                             Network::ListenerConfig* config)
    : ActiveListenerImplBase(parent, config), worker_index_(worker_index),
      concurrency_(concurrency), parent_(parent), listen_socket_(listen_socket),
      udp_dispatcher_(listener->dispatcher()), udp_listener_(std::move(listener)),
      udp_stats_({ALL_UDP_LISTENER_STATS(POOL_COUNTER_PREFIX(config->listenerScope(), "udp"))}),
      udp_listener_worker_router_(config_->udpListenerConfig()->listenerWorkerRouter(
          *listen_socket.connectionInfoProvider().localAddress())) {
  ASSERT(worker_index_ < concurrency_);
  udp_listener_worker_router_.registerWorkerForListener(*this);
}

ActiveUdpListenerBase::~ActiveUdpListenerBase() {
  udp_listener_worker_router_.unregisterWorkerForListener(*this);
}

void ActiveUdpListenerBase::startHotRestartDrain() {
  if (hot_restart_drain_timer_ != nullptr ||
      !Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.hot_restart_terminate_drained_parent")) {
    return;
  }
  hot_restart_drain_timer_ = udp_dispatcher_.createTimer([this]() {
    if (isDrained()) {
      hot_restart_drain_tracker_.reset();
    } else {
      hot_restart_drain_timer_->enableTimer(std::chrono::milliseconds(100));
    }
  });
  hot_restart_drain_timer_->enableTimer(std::chrono::milliseconds(100));
}

void ActiveUdpListenerBase::post(Network::UdpRecvData&& data) {
  ASSERT(!udp_dispatcher_.isThreadSafe(),
         "Shouldn't be posting if thread safe; use onWorkerData() instead.");

  auto address = listen_socket_.connectionInfoProvider().localAddress();
  // Posts can race the start of draining on the destination worker.
  udp_dispatcher_.post([data = std::move(data), tag = config_->listenerTag(), &parent = parent_,
                        address,
                        pending = std::make_shared<Network::HotRestartDrainTracker>()]() mutable {
    Network::UdpListenerCallbacksOptRef listener = parent.getUdpListenerCallbacks(tag, *address);
    if (listener.has_value()) {
      listener->onDataWorker(std::move(data));
    }
  });
}

void ActiveUdpListenerBase::onData(Network::UdpRecvData&& data) {
  uint32_t dest = worker_index_;

  // For concurrency == 1, the packet will always go to the current worker.
  if (concurrency_ > 1) {
    dest = destination(data);
    ASSERT(dest < concurrency_);
  }

  if (dest == worker_index_) {
    onDataWorker(std::move(data));
  } else {
    udp_listener_worker_router_.deliver(dest, std::move(data));
  }
}

ActiveRawUdpListener::ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                                           Network::UdpConnectionHandler& parent,
                                           Network::SocketSharedPtr listen_socket_ptr,
                                           Event::Dispatcher& dispatcher,
                                           Network::ListenerConfig& config)
    : ActiveRawUdpListener(worker_index, concurrency, parent, *listen_socket_ptr, listen_socket_ptr,
                           dispatcher, config) {}

ActiveRawUdpListener::ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                                           Network::UdpConnectionHandler& parent,
                                           Network::Socket& listen_socket,
                                           Network::SocketSharedPtr listen_socket_ptr,
                                           Event::Dispatcher& dispatcher,
                                           Network::ListenerConfig& config)
    : ActiveRawUdpListener(worker_index, concurrency, parent, listen_socket,
                           std::make_unique<Network::UdpListenerImpl>(
                               dispatcher, listen_socket_ptr, *this, dispatcher.timeSource(),
                               config.udpListenerConfig()->config().downstream_socket_config()),
                           config) {}

ActiveRawUdpListener::ActiveRawUdpListener(uint32_t worker_index, uint32_t concurrency,
                                           Network::UdpConnectionHandler& parent,
                                           Network::Socket& listen_socket,
                                           Network::UdpListenerPtr&& listener,
                                           Network::ListenerConfig& config)
    : ActiveUdpListenerBase(worker_index, concurrency, parent, listen_socket, std::move(listener),
                            &config) {
  // Create the filter chain on creating a new udp listener.
  config_->filterChainFactory().createUdpListenerFilterChain(*this, *this);

  // If filter is nullptr warn that we will be dropping packets. This is an edge case and should
  // only happen due to a bad factory. It's not worth adding per-worker error handling for this.
  if (read_filters_.empty()) {
    ENVOY_LOG(warn, "UDP listener has no filters. Packets will be dropped.");
  }

  // Create udp_packet_writer
  udp_packet_writer_ = config_->udpListenerConfig()->packetWriterFactory().createUdpPacketWriter(
      listen_socket_.ioHandle(), config.listenerScope(), /*dispatcher=*/udp_listener_->dispatcher(),
      /*on_can_write_cb=*/[]() {});
}

void ActiveRawUdpListener::onDataWorker(Network::UdpRecvData&& data) {
  if (udp_listener_ == nullptr && !non_dispatched_udp_packet_handler_.has_value()) {
    // Already shut down.
    return;
  }

  if (non_dispatched_udp_packet_handler_.has_value() &&
      !active_sessions_.contains(data.addresses_)) {
    // Draining for hot restart: this session isn't ours, hand it to the child instance.
    non_dispatched_udp_packet_handler_->handle(
        worker_index_, *listen_socket_.connectionInfoProvider().localAddress(), std::move(data));
    return;
  }

  for (auto& read_filter : read_filters_) {
    Network::FilterStatus status = read_filter->onData(data);
    if (status == Network::FilterStatus::StopIteration) {
      return;
    }
  }
}

void ActiveRawUdpListener::onReadReady() {}

void ActiveRawUdpListener::onWriteReady(const Network::Socket&) {
  // TODO(sumukhs): This is not used now. When write filters are implemented, this is a
  // trigger to invoke the on write ready API on the filters which is when they can write
  // data.

  // Clear write_blocked_ status for udpPacketWriter.
  udp_packet_writer_->setWritable();
}

void ActiveRawUdpListener::onReceiveError(Api::IoError::IoErrorCode error_code) {
  for (auto& read_filter : read_filters_) {
    Network::FilterStatus status = read_filter->onReceiveError(error_code);
    if (status == Network::FilterStatus::StopIteration) {
      return;
    }
  }
}

void ActiveRawUdpListener::addReadFilter(Network::UdpListenerReadFilterPtr&& filter) {
  read_filters_.emplace_back(std::move(filter));
}

Network::UdpListener& ActiveRawUdpListener::udpListener() { return *udp_listener_; }

bool ActiveRawUdpListener::isDrained() {
  return active_sessions_.empty() &&
         std::all_of(read_filters_.begin(), read_filters_.end(),
                     [](const auto& filter) { return filter->isDrained(); }) &&
         udp_packet_writer_->flush().ok();
}

Network::UdpHotRestartSessionHandlePtr ActiveRawUdpListener::registerHotRestartSession(
    const Network::Address::InstanceConstSharedPtr& local_address,
    const Network::Address::InstanceConstSharedPtr& peer_address) {
  Network::UdpRecvData::LocalPeerAddresses key{local_address, peer_address};
  const bool inserted = active_sessions_.insert(key).second;
  ASSERT(inserted, "hot restart session registered twice");
  return std::make_unique<UdpHotRestartSessionHandleImpl>([this, key = std::move(key)]() {
    const size_t erased = active_sessions_.erase(key);
    ASSERT(erased == 1, "hot restart session unregistered while unknown");
  });
}

} // namespace Server
} // namespace Envoy
