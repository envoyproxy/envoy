#include "source/server/hot_restarting_parent.h"

#include "envoy/server/instance.h"
#include "envoy/stats/stats.h"

#include "source/common/memory/stats.h"
#include "source/common/network/hot_restart_drain_tracker.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/stat_merger.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/utility.h"

namespace Envoy {
namespace Server {

using HotRestartMessage = envoy::HotRestartMessage;

namespace {

// Records a metric's programmatic tags into the tag map keyed by the metric's fully qualified
// name, so the hot restart child can re-create the stat with identical labels. Entries are
// emitted only for metrics whose tags did NOT come from tag extraction: extraction on the child
// re-derives extracted tags from the name during the merge (the common case, including the
// default tag regexes), so re-transmitting those would only bloat the transfer. Tags supplied
// programmatically at creation (whose values are embedded in the flat name) are the ones that
// need the metadata.
void recordTags(Protobuf::Map<std::string, HotRestartMessage::Reply::Stats::MetricTags>* tag_map,
                const std::string& name, const Stats::Metric& metric) {
  if (!metric.noTagExtraction()) {
    return;
  }
  const Stats::TagVector tags = metric.tags();
  if (tags.empty()) {
    return;
  }
  HotRestartMessage::Reply::Stats::MetricTags& tagged = (*tag_map)[name];
  tagged.set_base_name(metric.tagExtractedName());
  tagged.mutable_tags()->Reserve(tags.size());
  for (const Stats::Tag& tag : tags) {
    HotRestartMessage::Reply::Stats::Tag* tag_proto = tagged.add_tags();
    tag_proto->set_name(tag.name_);
    tag_proto->set_value(tag.value_);
  }
}

} // namespace

HotRestartingParent::HotRestartingParent(int base_id, int restart_epoch,
                                         const std::string& socket_path, mode_t socket_mode)
    : HotRestartingBase(base_id), restart_epoch_(restart_epoch) {
  std::string socket_path_udp = socket_path + "_udp";
  child_address_ = main_rpc_stream_.createDomainSocketAddress(restart_epoch_ + 1, "child",
                                                              socket_path, socket_mode);
  child_address_udp_forwarding_ = udp_forwarding_rpc_stream_.createDomainSocketAddress(
      restart_epoch_ + 1, "child", socket_path_udp, socket_mode);
  main_rpc_stream_.bindDomainSocket(restart_epoch_, "parent", socket_path, socket_mode);
  udp_forwarding_rpc_stream_.bindDomainSocket(restart_epoch_, "parent", socket_path_udp,
                                              socket_mode);
}

void HotRestartingParent::sendHotRestartMessage(envoy::HotRestartMessage&& msg) {
  ASSERT(dispatcher_.has_value());
  // Cover the worker-to-main post until the packet enters the RPC send queue.
  dispatcher_->post([this, msg = std::move(msg),
                     pending = std::make_unique<Network::HotRestartDrainTracker::Scope>(
                         hot_restart_drain_tracker_)]() {
    if (!udp_forwarding_rpc_stream_.queueHotRestartMessage(child_address_udp_forwarding_, msg)) {
      udp_forwarding_dropped_->inc();
      ENVOY_LOG_PERIODIC(warn, std::chrono::seconds(5),
                         "hot restart udp forwarding queue is full ({} bytes in {} datagrams); "
                         "dropping forwarded packets",
                         udp_forwarding_rpc_stream_.sendQueueBytes(),
                         udp_forwarding_rpc_stream_.sendQueueDatagrams());
      return;
    }
    flushUdpForwarding();
  });
}

void HotRestartingParent::flushUdpForwarding() {
  const uint64_t queued_before = udp_forwarding_rpc_stream_.sendQueueDatagrams();
  const bool flushed = udp_forwarding_rpc_stream_.flushSendQueue();
  const uint64_t queued_after = udp_forwarding_rpc_stream_.sendQueueDatagrams();
  if (flushed) {
    // Either everything went, or the stream dropped its queue on a fatal send error.
    udp_forwarding_datagrams_->add(queued_before - queued_after -
                                   udp_forwarding_rpc_stream_.lastFlushDropped());
    udp_forwarding_dropped_->add(udp_forwarding_rpc_stream_.lastFlushDropped());
    return;
  }
  udp_forwarding_datagrams_->add(queued_before - queued_after);
  udp_forwarding_retries_->inc();
  // The child's socket is full; retry once it has had a moment to drain it. After shutdown()
  // there is no timer any more: whatever is still queued is dropped with the stream.
  if (udp_forwarding_retry_timer_ != nullptr) {
    udp_forwarding_retry_timer_->enableTimer(UDP_FORWARDING_RETRY_INTERVAL);
  }
}

// Network::NonDispatchedUdpPacketHandler
void HotRestartingParent::Internal::handle(uint32_t worker_index,
                                           const Network::Address::Instance& listener_address,
                                           const Network::UdpRecvData& packet) {
  envoy::HotRestartMessage msg;
  auto* packet_msg = msg.mutable_request()->mutable_forwarded_udp_packet();
  packet_msg->set_local_addr(Network::Utility::urlFromDatagramAddress(*packet.addresses_.local_));
  packet_msg->set_listener_addr(Network::Utility::urlFromDatagramAddress(listener_address));
  if (listener_address.networkNamespace().has_value()) {
    packet_msg->set_network_namespace(*listener_address.networkNamespace());
  }
  packet_msg->set_peer_addr(Network::Utility::urlFromDatagramAddress(*packet.addresses_.peer_));
  packet_msg->set_receive_time_epoch_microseconds(
      std::chrono::duration_cast<std::chrono::microseconds>(packet.receive_time_.time_since_epoch())
          .count());
  *packet_msg->mutable_payload() = packet.buffer_->toString();
  packet_msg->set_worker_index(worker_index);
  udp_sender_.sendHotRestartMessage(std::move(msg));
}

void HotRestartingParent::initialize(Event::Dispatcher& dispatcher, Server::Instance& server) {
  socket_event_ = dispatcher.createFileEvent(
      main_rpc_stream_.domain_socket_,
      [this](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        onSocketEvent();
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  udp_forwarding_retry_timer_ = dispatcher.createTimer([this]() { flushUdpForwarding(); });
  // As with hotRestartGeneration(): created once, here, with dynamic names.
  Stats::Scope& scope = *server.stats().rootScope();
  udp_forwarding_datagrams_ = &Stats::Utility::counterFromElements(
      scope, {Stats::DynamicName("server.hot_restart_udp_forwarding_datagrams")});
  udp_forwarding_retries_ = &Stats::Utility::counterFromElements(
      scope, {Stats::DynamicName("server.hot_restart_udp_forwarding_retries")});
  udp_forwarding_dropped_ = &Stats::Utility::counterFromElements(
      scope, {Stats::DynamicName("server.hot_restart_udp_forwarding_dropped")});
  dispatcher_ = dispatcher;
  hot_restart_drain_tracker_ =
      Network::HotRestartDrainTracker::get(server.serverFactoryContext().singletonManager());
  internal_ = std::make_unique<Internal>(&server, *this);
}

void HotRestartingParent::onSocketEvent() {
  std::unique_ptr<HotRestartMessage> wrapped_request;
  while ((wrapped_request = main_rpc_stream_.receiveHotRestartMessage(RpcStream::Blocking::No))) {
    if (wrapped_request->requestreply_case() == HotRestartMessage::kReply) {
      ENVOY_LOG(error, "child sent us a HotRestartMessage reply (we want requests); ignoring.");
      HotRestartMessage wrapped_reply;
      wrapped_reply.set_didnt_recognize_your_last_message(true);
      main_rpc_stream_.sendHotRestartMessage(child_address_, wrapped_reply);
      continue;
    }
    switch (wrapped_request->request().request_case()) {
    case HotRestartMessage::Request::kShutdownAdmin: {
      main_rpc_stream_.sendHotRestartMessage(child_address_, internal_->shutdownAdmin());
      break;
    }

    case HotRestartMessage::Request::kPassListenSocket: {
      main_rpc_stream_.sendHotRestartMessage(
          child_address_, internal_->getListenSocketsForChild(wrapped_request->request()));
      break;
    }

    case HotRestartMessage::Request::kStats: {
      HotRestartMessage wrapped_reply;
      internal_->exportStatsToChild(wrapped_reply.mutable_reply()->mutable_stats());
      main_rpc_stream_.sendHotRestartMessage(child_address_, wrapped_reply);
      break;
    }

    case HotRestartMessage::Request::kDrainStatus: {
      HotRestartMessage wrapped_reply;
      internal_->exportDrainStatusToChild(wrapped_reply.mutable_reply()->mutable_drain_status(),
                                          wrapped_request->request().drain_status(),
                                          udp_forwarding_rpc_stream_.sendQueueDatagrams() == 0);
      main_rpc_stream_.sendHotRestartMessage(child_address_, wrapped_reply, /*allow_failure=*/true);
      break;
    }

    case HotRestartMessage::Request::kDrainListeners: {
      internal_->drainListeners();
      break;
    }

    case HotRestartMessage::Request::kTerminate: {
      ENVOY_LOG(info, "shutting down due to child request");
      kill(getpid(), SIGTERM);
      break;
    }

    case HotRestartMessage::Request::kTestConnection: {
      break;
    }

    default: {
      ENVOY_LOG(error, "child sent us an unfamiliar type of HotRestartMessage; ignoring.");
      HotRestartMessage wrapped_reply;
      wrapped_reply.set_didnt_recognize_your_last_message(true);
      main_rpc_stream_.sendHotRestartMessage(child_address_, wrapped_reply);
      break;
    }
    }
  }
}

void HotRestartingParent::shutdown() {
  socket_event_.reset();
  udp_forwarding_retry_timer_.reset();
}

HotRestartingParent::Internal::Internal(Server::Instance* server,
                                        HotRestartMessageSender& udp_sender)
    : server_(server), udp_sender_(udp_sender),
      hot_restart_drain_tracker_(
          Network::HotRestartDrainTracker::get(server->serverFactoryContext().singletonManager())) {
  Stats::Gauge& hot_restart_generation = hotRestartGeneration(*server->stats().rootScope());
  hot_restart_generation.inc();
}

HotRestartMessage HotRestartingParent::Internal::shutdownAdmin() {
  server_->shutdownAdmin();
  HotRestartMessage wrapped_reply;
  wrapped_reply.mutable_reply()->mutable_shutdown_admin()->set_original_start_time_unix_seconds(
      server_->startTimeFirstEpoch());
  wrapped_reply.mutable_reply()->mutable_shutdown_admin()->set_enable_reuse_port_default(
      server_->enableReusePortDefault());
  return wrapped_reply;
}

HotRestartMessage
HotRestartingParent::Internal::getListenSocketsForChild(const HotRestartMessage::Request& request) {
  HotRestartMessage wrapped_reply;
  wrapped_reply.mutable_reply()->mutable_pass_listen_socket()->set_fd(-1);
  Network::Address::InstanceConstSharedPtr addr =
      THROW_OR_RETURN_VALUE(Network::Utility::resolveUrl(request.pass_listen_socket().address()),
                            Network::Address::InstanceConstSharedPtr);
  absl::string_view ns = request.pass_listen_socket().network_namespace();
  if (!ns.empty() && addr->ip() != nullptr) {
    addr = addr->withNetworkNamespace(ns);
  }

  for (const auto& listener : server_->listenerManager().listeners()) {
    for (auto& socket_factory : listener.get().listenSocketFactories()) {
      if (*socket_factory->localAddress() == *addr && listener.get().bindToPort()) {
        StatusOr<Network::Socket::Type> socket_type =
            Network::Utility::socketTypeFromUrl(request.pass_listen_socket().address());
        // socketTypeFromUrl should return a valid value since resolveUrl returned a valid address.
        ASSERT(socket_type.ok());

        // Workers close their UDP sockets once the child has taken them over.
        if (socket_factory->socketType() == *socket_type &&
            !(udp_stop_requested_ && *socket_type == Network::Socket::Type::Datagram)) {
          // worker_index() will default to 0 if not set which is the behavior before this field
          // was added. Thus, this should be safe for both roll forward and roll back.
          if (request.pass_listen_socket().worker_index() < server_->options().concurrency()) {
            Network::SocketSharedPtr socket =
                socket_factory->getListenSocket(request.pass_listen_socket().worker_index());
            wrapped_reply.mutable_reply()->mutable_pass_listen_socket()->set_fd(
                socket->ioHandle().fdDoNotUse());
            if (*socket_type == Network::Socket::Type::Datagram) {
              udp_sockets_inherited_.insert(socket);
            }
          }
          break;
        }
      }
    }
  }
  return wrapped_reply;
}

// TODO(fredlas) if there are enough stats for stat name length to become an issue, this current
// implementation can negate the benefit of symbolized stat names by periodically reaching the
// magnitude of memory usage that they are meant to avoid, since this map holds full-string
// names. The problem can be solved by splitting the export up over many chunks.
void HotRestartingParent::Internal::exportStatsToChild(HotRestartMessage::Reply::Stats* stats) {
  server_->stats().forEachSinkedGauge(nullptr, [this, stats](Stats::Gauge& gauge) mutable {
    if (gauge.used()) {
      const std::string name = gauge.name();
      (*stats->mutable_gauges())[name] = gauge.value();
      recordDynamics(stats, name, gauge.statName());
      recordTags(stats->mutable_gauge_tags(), name, gauge);
    }
  });

  server_->stats().forEachSinkedCounter(nullptr, [this, stats](Stats::Counter& counter) mutable {
    if (counter.used()) {
      // The hot restart parent is expected to have stopped its normal stat exporting (and so
      // latching) by the time it begins exporting to the hot restart child.
      uint64_t latched_value = counter.latch();
      if (latched_value > 0) {
        const std::string name = counter.name();
        (*stats->mutable_counter_deltas())[name] = latched_value;
        recordDynamics(stats, name, counter.statName());
        recordTags(stats->mutable_counter_tags(), name, counter);
      }
    }
  });
  stats->set_memory_allocated(Memory::Stats::totalCurrentlyAllocated());
  stats->set_num_connections(server_->listenerManager().numConnections());
}

void HotRestartingParent::Internal::exportDrainStatusToChild(
    HotRestartMessage::Reply::DrainStatus* status,
    const HotRestartMessage::Request::DrainStatus& request, bool udp_forwarding_flushed) {
  const bool was_ready = std::exchange(ready_at_last_check_, false);
  // The child already reads its inherited UDP sockets, so stop reading ours right away.
  if (request.stop_udp_listeners() && !udp_stop_requested_) {
    udp_stop_requested_ = true;
    Network::ExtraShutdownListenerOptions options;
    options.stop_udp_reading_ = true;
    // Pending until every worker has stopped reading.
    server_->listenerManager().stopListeners(
        ListenerManager::StopListenersType::All, options,
        [stopping = std::make_shared<Network::HotRestartDrainTracker::Scope>(
             hot_restart_drain_tracker_)]() mutable { stopping.reset(); });
  }
  if (!draining_) {
    return;
  }
  const auto blocked = [this](absl::string_view reason) {
    const MonotonicTime now = server_->timeSource().monotonicTime();
    if (!last_drain_log_time_.has_value() ||
        now - last_drain_log_time_.value() >= std::chrono::seconds(30)) {
      last_drain_log_time_ = now;
      ENVOY_LOG_MISC(info, "hot restart parent is still draining: {}", reason);
    }
  };
  if (!udp_forwarding_flushed) {
    blocked("UDP forwarding queue is not empty");
    return;
  }
  if (server_->listenerManager().numConnections() != 0) {
    blocked("downstream connections remain");
    return;
  }
  if (!server_->listenerManager().listeners(ListenerManager::ListenerState::WARMING).empty()) {
    blocked("listeners are warming");
    return;
  }
  bool has_udp_listener = false;
  for (Network::ListenerConfig& listener :
       server_->listenerManager().listeners(ListenerManager::ListenerState::ALL)) {
    // These paths need drain accounting beyond TCP connection resources.
    if (listener.internalListenerConfig().has_value()) {
      blocked("internal listeners require the parent shutdown timeout");
      return;
    }
    if (listener.handOffRestoredDestinationConnections()) {
      blocked("restored-destination handoff requires the parent shutdown timeout");
      return;
    }
    if (listener.udpListenerConfig().has_value()) {
      if (!listener.udpListenerConfig()->config().has_quic_options() &&
          !Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.udp_hot_restart_session_handoff")) {
        blocked("raw UDP session handoff is disabled");
        return;
      }
      // Closing a socket the child did not inherit (with fewer workers, or a listener missing from
      // its config) would drop its queued datagrams, so keep the shutdown timeout instead.
      for (auto& factory : listener.listenSocketFactories()) {
        for (uint32_t worker = 0; worker < server_->options().concurrency(); ++worker) {
          if (!udp_sockets_inherited_.contains(factory->getListenSocket(worker))) {
            blocked("the child did not inherit every UDP socket");
            return;
          }
        }
      }
      has_udp_listener = true;
      continue;
    }
    for (auto& factory : listener.listenSocketFactories()) {
      for (uint32_t worker = 0; worker < server_->options().concurrency(); ++worker) {
        if (factory->getListenSocket(worker)->isOpen()) {
          blocked("TCP listening sockets remain open");
          return;
        }
      }
    }
    // This includes accepted sockets still running listener filters or queued for balancing.
    if (listener.openConnections().count() != 0) {
      blocked("accepted connections are still pending");
      return;
    }
  }
  const bool udp_listeners_active = has_udp_listener && !udp_stop_requested_;
  if (udp_listeners_active) {
    Network::ExtraShutdownListenerOptions options;
    options.non_dispatched_udp_packet_handler_ = *this;
    options.check_hot_restart_drain_ = true;
    server_->listenerManager().stopListeners(ListenerManager::StopListenersType::All, options);
  }
  if (!hot_restart_drain_tracker_->hasPendingWork()) {
    status->set_udp_listeners_drained(udp_listeners_active);
    ready_at_last_check_ = !udp_listeners_active;
    // Wait one more check for async work that outlives connections, such as access logs.
    status->set_ready_to_terminate(was_ready && ready_at_last_check_);
  } else {
    blocked("tracked work remains, including UDP sessions, queued packets or upstream flushes");
  }
}

void HotRestartingParent::Internal::recordDynamics(HotRestartMessage::Reply::Stats* stats,
                                                   const std::string& name,
                                                   Stats::StatName stat_name) {
  // Compute an array of spans describing which components of the stat name are
  // dynamic. This is needed so that when the child recovers the StatName, it
  // correlates with how the system generates those stats, with the same exact
  // components using a dynamic representation.
  //
  // See https://github.com/envoyproxy/envoy/issues/9874 for more details.
  Stats::DynamicSpans spans = server_->stats().symbolTable().getDynamicSpans(stat_name);

  // Convert that C++ structure (controlled by stat_merger.cc) into a protobuf
  // for serialization.
  if (!spans.empty()) {
    HotRestartMessage::Reply::RepeatedSpan spans_proto;
    for (const Stats::DynamicSpan& span : spans) {
      HotRestartMessage::Reply::Span* span_proto = spans_proto.add_spans();
      span_proto->set_first(span.first);
      span_proto->set_last(span.second);
    }
    (*stats->mutable_dynamics())[name] = spans_proto;
  }
}

void HotRestartingParent::Internal::drainListeners() {
  Network::ExtraShutdownListenerOptions options;
  options.non_dispatched_udp_packet_handler_ = *this;
  server_->drainListeners(options);
  draining_ = true;
}

} // namespace Server
} // namespace Envoy
