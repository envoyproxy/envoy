#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"

#include <algorithm>
#include <string>

#include "envoy/common/platform.h"
#include "envoy/event/file_event.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/logger.h"
#include "source/common/common/random_generator.h"
#include "source/common/runtime/runtime_features.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"

#include "absl/strings/string_view.h"
#include "fmt/format.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

constexpr absl::string_view kMainThreadDispatcherName = "main_thread";

namespace {

std::string maybeBuildTenantScopedIdentifier(bool tenant_isolation_enabled,
                                             absl::string_view tenant_id,
                                             absl::string_view identifier) {
  if (tenant_isolation_enabled && !tenant_id.empty()) {
    return ReverseConnectionUtility::buildTenantScopedIdentifier(tenant_id, identifier);
  }

  return std::string(identifier);
}

AccessLog::AccessLogType closeAccessLogType(const ReverseTunnelLifecycleInfo& lifecycle) {
  return lifecycle.handed_off_to_upstream ? AccessLog::AccessLogType::UpstreamEnd
                                          : AccessLog::AccessLogType::TcpConnectionEnd;
}

} // namespace

std::vector<UpstreamSocketManager*> UpstreamSocketManager::socket_managers_{};
absl::Mutex UpstreamSocketManager::socket_manager_lock{};

// UpstreamSocketManager implementation
UpstreamSocketManager::UpstreamSocketManager(Event::Dispatcher& dispatcher,
                                             ReverseTunnelAcceptorExtension* extension)
    : dispatcher_(dispatcher), random_generator_(std::make_unique<Random::RandomGeneratorImpl>()),
      extension_(extension) {
  ENVOY_LOG(debug, "reverse_tunnel: creating socket manager with stats integration.");

  // Only worker threads should handle data plane connections; skip the main thread.
  const std::string& dispatcher_name = dispatcher_.name();
  if (dispatcher_name != kMainThreadDispatcherName) {
    absl::WriterMutexLock lock(UpstreamSocketManager::socket_manager_lock);
    UpstreamSocketManager::socket_managers_.push_back(this);
    ENVOY_LOG(debug, "reverse_tunnel: registered socket manager for dispatcher: {}",
              dispatcher_name);
  } else {
    ENVOY_LOG(debug, "reverse_tunnel: skipping socket manager registration for main thread");
  }
}

UpstreamSocketManager&
UpstreamSocketManager::pickLeastLoadedSocketManager(const std::string& node_id,
                                                    const std::string& cluster_id) {
  UpstreamSocketManager* target_socket_manager = this;
  const std::string source_worker = this->dispatcher_.name();
  std::string dest_worker;
  int min_node_count;
  {
    absl::WriterMutexLock lock(UpstreamSocketManager::socket_manager_lock);
    const auto count_for_node = [&node_id](const UpstreamSocketManager& manager) {
      auto it = manager.node_to_conn_count_map_.find(node_id);
      return it == manager.node_to_conn_count_map_.end() ? 0 : it->second;
    };
    min_node_count = count_for_node(*this);
    for (UpstreamSocketManager* socket_manager : socket_managers_) {
      if (socket_manager->extension_ != extension_) {
        continue;
      }
      const int node_count = count_for_node(*socket_manager);
      if (node_count < min_node_count) {
        target_socket_manager = socket_manager;
        min_node_count = node_count;
      }
    }
    target_socket_manager->node_to_conn_count_map_[node_id] = min_node_count + 1;
    dest_worker = target_socket_manager->dispatcher_.name();
  }

  if (source_worker != dest_worker) {
    ENVOY_LOG(info,
              "reverse_tunnel: Rebalancing socket from worker {} to worker {} with min "
              "count {} for node {} cluster {}",
              source_worker, dest_worker, min_node_count, node_id, cluster_id);
  }
  ENVOY_LOG(debug, "reverse_tunnel: Incremented count for node {}: {}", node_id,
            min_node_count + 1);
  return *target_socket_manager;
}

void UpstreamSocketManager::decrementIdleCount(const std::string& node_id) {
  absl::WriterMutexLock wlock(UpstreamSocketManager::socket_manager_lock);
  auto it = node_to_conn_count_map_.find(node_id);
  if (it == node_to_conn_count_map_.end()) {
    IS_ENVOY_BUG(fmt::format("reverse_tunnel: no idle count to decrement for node {}", node_id));
    return;
  }
  if (--it->second == 0) {
    node_to_conn_count_map_.erase(it);
  }
}

void UpstreamSocketManager::onGoAway(int fd) {
  auto node_it = fd_to_node_map_.find(fd);
  if (node_it == fd_to_node_map_.end()) {
    ENVOY_LOG(warn, "reverse_tunnel: fd {} not found in fd_to_node_map_.", fd);
    return;
  }
  auto cluster_it = fd_to_cluster_map_.find(fd);
  if (cluster_it == fd_to_cluster_map_.end()) {
    ENVOY_LOG(warn, "reverse_tunnel: fd {} not found in fd_to_cluster_map_.", fd);
    return;
  }

  if (auto extension = getUpstreamExtension()) {
    extension->reportGoAway(node_it->second, cluster_it->second, fd);
  }
}

void UpstreamSocketManager::handoffSocketToWorker(
    const std::string& node_id, const std::string& cluster_id, Network::ConnectionSocketPtr socket,
    const std::chrono::milliseconds& ping_interval, absl::string_view tenant_id,
    absl::string_view initiator_worker_id, absl::string_view initiator_connection_id,
    bool skip_detailed_stats) {
  dispatcher_.post([this, node_id, cluster_id, ping_interval, tenant_id = std::string(tenant_id),
                    initiator_worker_id = std::string(initiator_worker_id),
                    initiator_connection_id = std::string(initiator_connection_id),
                    skip_detailed_stats, socket = std::move(socket)]() mutable -> void {
    this->addConnectionSocket(node_id, cluster_id, std::move(socket), ping_interval,
                              true /* rebalanced */, tenant_id, initiator_worker_id,
                              initiator_connection_id, true /* counted_for_rebalancing */,
                              skip_detailed_stats);
  });
}

void UpstreamSocketManager::addConnectionSocket(
    const std::string& node_id, const std::string& cluster_id, Network::ConnectionSocketPtr socket,
    const std::chrono::milliseconds& ping_interval, bool rebalanced, absl::string_view tenant_id,
    absl::string_view initiator_worker_id, absl::string_view initiator_connection_id,
    bool counted_for_rebalancing, bool skip_detailed_stats) {
  // Both node_id and cluster_id are mandatory for consistent state management and stats tracking.
  if (node_id.empty() || cluster_id.empty()) {
    ENVOY_LOG(error,
              "reverse_tunnel: node_id or cluster_id cannot be empty. node: '{}', cluster: '{}'.",
              node_id, cluster_id);
    return;
  }

  const std::string scoped_node_id =
      maybeBuildTenantScopedIdentifier(tenant_isolation_enabled_, tenant_id, node_id);
  const std::string scoped_cluster_id =
      maybeBuildTenantScopedIdentifier(tenant_isolation_enabled_, tenant_id, cluster_id);

  // If not already rebalanced, check if we should move this socket to a different worker thread.
  if (!rebalanced) {
    UpstreamSocketManager& target_manager =
        pickLeastLoadedSocketManager(scoped_node_id, scoped_cluster_id);
    if (&target_manager != this) {
      ENVOY_LOG(debug,
                "reverse_tunnel: Rebalancing socket to a different worker thread for node: "
                "{} cluster: {}",
                node_id, cluster_id);
      target_manager.handoffSocketToWorker(node_id, cluster_id, std::move(socket), ping_interval,
                                           tenant_id, initiator_worker_id, initiator_connection_id,
                                           skip_detailed_stats);
      return;
    }
    counted_for_rebalancing = true;
  }

  ENVOY_LOG(debug, "reverse_tunnel: adding connection for node: {}, cluster: {}.", node_id,
            cluster_id);

  const int fd = socket->ioHandle().fdDoNotUse();
  const std::string& connectionKey = socket->connectionInfoProvider().localAddress()->asString();

  ENVOY_LOG(debug, "reverse_tunnel: adding socket with FD: {} for node: {}, cluster: {}.", fd,
            node_id, cluster_id);

  // Store node -> cluster mapping.
  ENVOY_LOG(trace, "reverse_tunnel: adding mapping node {} -> cluster {}.", scoped_node_id,
            scoped_cluster_id);
  if (node_to_cluster_map_.find(scoped_node_id) == node_to_cluster_map_.end()) {
    node_to_cluster_map_[scoped_node_id] = scoped_cluster_id;
    cluster_to_node_info_map_[scoped_cluster_id].nodes.push_back(scoped_node_id);
  }

  fd_to_node_map_[fd] = scoped_node_id;
  fd_to_cluster_map_[fd] = scoped_cluster_id;
  fd_to_lifecycle_info_[fd] =
      ReverseTunnelLifecycleInfo{.node_id = node_id,
                                 .cluster_id = cluster_id,
                                 .tenant_id = std::string(tenant_id),
                                 .local_address = socket->connectionInfoProvider().localAddress(),
                                 .remote_address = socket->connectionInfoProvider().remoteAddress(),
                                 .worker = dispatcher_.name(),
                                 .initiator_worker_id = std::string(initiator_worker_id),
                                 .initiator_connection_id = std::string(initiator_connection_id),
                                 .fd = fd};
  node_to_active_fd_count_[scoped_node_id]++;
  node_to_selectable_fd_count_[scoped_node_id]++;

  // Create per-connection timeout timer for ping responses.
  fd_to_timer_map_[fd] = dispatcher_.createTimer([this, fd]() { onPingTimeout(fd); });

  accepted_reverse_connections_[scoped_node_id].push_back(std::move(socket));
  fd_to_socket_it_map_[fd] = std::prev(accepted_reverse_connections_[scoped_node_id].end());
  if (counted_for_rebalancing) {
    counted_idle_fds_.insert(fd);
  }
  Network::ConnectionSocketPtr& socket_ref = accepted_reverse_connections_[scoped_node_id].back();

  if (skip_detailed_stats) {
    skip_detailed_stats_fds_.insert(fd);
  }

  // Update stats registry.
  if (auto extension = getUpstreamExtension()) {
    extension->updateConnectionStats(scoped_node_id, scoped_cluster_id, true /* increment */,
                                     tenant_isolation_enabled_,
                                     /*emit_detailed_stats=*/!skip_detailed_stats);
    extension->updateIdleSocketStats(node_to_cluster_map_[scoped_node_id], true /* increment */,
                                     tenant_isolation_enabled_,
                                     /*emit_detailed_stats=*/!skip_detailed_stats);
    extension->emitSyntheticLifecycleLog(kLifecycleEventTunnelSetup, fd_to_lifecycle_info_[fd],
                                         dispatcher_.timeSource(),
                                         AccessLog::AccessLogType::TcpUpstreamConnected);
    ENVOY_LOG(debug, "reverse_tunnel: updated stats registry for node '{}' cluster '{}'.",
              scoped_node_id, scoped_cluster_id);
  }

  // onPingResponse() expects a ping reply on the socket.
  fd_to_event_map_[fd] = dispatcher_.createFileEvent(
      fd,
      [this, &socket_ref](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        onPingResponse(socket_ref->ioHandle());
        return absl::OkStatus();
      },
      Event::PlatformDefaultTriggerType, Event::FileReadyType::Read);

  // Store the per-connection ping interval so listeners with different intervals do not interfere.
  fd_to_ping_interval_map_[fd] = ping_interval;

  // Create per-connection send timer with jitter (matching HTTP/2 keepalive pattern).
  fd_to_ping_send_timer_map_[fd] =
      dispatcher_.createTimer([this, fd]() { sendPingForConnection(fd); });
  fd_to_ping_send_timer_map_[fd]->enableTimer(
      std::chrono::milliseconds(pingIntervalWithJitterMs(ping_interval)));

  // Note the reverse connection start time.
  fd_to_start_time_map_[fd] = dispatcher_.timeSource().monotonicTime();

  ENVOY_LOG(debug, "reverse_tunnel: added socket to maps. node: {} connection key: {} fd: {}.",
            scoped_node_id, connectionKey, fd);
}

bool UpstreamSocketManager::canAcceptConnection(absl::string_view node_id,
                                                absl::string_view tenant_id,
                                                uint32_t max_connections_override) const {
  const std::string scoped_node_id =
      maybeBuildTenantScopedIdentifier(tenant_isolation_enabled_, tenant_id, node_id);
  auto it = node_to_active_fd_count_.find(scoped_node_id);
  const uint32_t count = it == node_to_active_fd_count_.end() ? 0 : it->second;
  const uint32_t limit =
      max_connections_override > 0 ? max_connections_override : max_connections_per_node_;
  return count < limit;
}

Network::ConnectionSocketPtr
UpstreamSocketManager::getConnectionSocket(const std::string& node_id) {

  ENVOY_LOG(debug, "reverse_tunnel: getConnectionSocket() called with node_id: {}.", node_id);

  if (node_to_cluster_map_.find(node_id) == node_to_cluster_map_.end()) {
    ENVOY_LOG(error, "reverse_tunnel: cluster to node mapping changed for node: {}.", node_id);
    return nullptr;
  }

  const std::string& cluster_id = node_to_cluster_map_[node_id];

  ENVOY_LOG(debug, "reverse_tunnel: looking for socket. node: {} cluster: {}.", node_id,
            cluster_id);

  // Find first available socket for the node.
  auto node_sockets_it = accepted_reverse_connections_.find(node_id);
  if (node_sockets_it == accepted_reverse_connections_.end() || node_sockets_it->second.empty()) {
    ENVOY_LOG(debug, "reverse_tunnel: no available sockets for node: {}.", node_id);
    return nullptr;
  }

  // Debugging: Print the number of free sockets on this worker thread.
  ENVOY_LOG(trace, "reverse_tunnel: found {} sockets for node: {}.", node_sockets_it->second.size(),
            node_id);

  // Take the oldest socket of the node.
  auto& sockets = node_sockets_it->second;
  const Network::ConnectionSocketPtr& front = sockets.front();
  ENVOY_LOG(debug,
            "reverse_tunnel: reverse connection socket found. fd: {} connection key: {} "
            "node: {} cluster: {}.",
            front->ioHandle().fdDoNotUse(),
            front->connectionInfoProvider().remoteAddress()->asString(), node_id, cluster_id);
  return checkOutSocket(node_id, sockets, sockets.begin(), false /* onboarded */);
}

TunnelOnboardingResult UpstreamSocketManager::onboardSocket(const int fd,
                                                            TunnelOnboarding& onboarding) {
  // A call that the pool's connect reaches inside another would take the other call's slot.
  if (onboarding_slot_.has_value()) {
    ENVOY_LOG(debug,
              "reverse_tunnel: onboarding already runs on this worker; not onboarding fd {}.", fd);
    return TunnelOnboardingResult::NotParked;
  }
  const auto node_it = fd_to_node_map_.find(fd);
  const auto response_timer_it = fd_to_timer_map_.find(fd);
  // A socket is parked once its read event and send timer exist, which addConnectionSocket()
  // creates after its setup log.
  if (node_it == fd_to_node_map_.end() || !fd_to_socket_it_map_.contains(fd) ||
      response_timer_it == fd_to_timer_map_.end() || !fd_to_event_map_.contains(fd) ||
      !fd_to_ping_send_timer_map_.contains(fd)) {
    ENVOY_LOG(debug, "reverse_tunnel: fd {} is not a parked socket; not onboarding it.", fd);
    return TunnelOnboardingResult::NotParked;
  }
  if (fd == fd_in_ping_read_) {
    ENVOY_LOG(debug, "reverse_tunnel: fd {} is in its own read event; not onboarding it.", fd);
    return TunnelOnboardingResult::NotParked;
  }
  if (draining_fds_.contains(fd)) {
    ENVOY_LOG(debug, "reverse_tunnel: fd {} is draining; not onboarding it.", fd);
    return TunnelOnboardingResult::NotParked;
  }
  // The rest of a partly read response would reach the pool's codec.
  if (response_timer_it->second->enabled() || fd_to_ping_misses_.contains(fd) ||
      fd_to_unanswered_pings_.contains(fd) || fd_to_partial_ping_.contains(fd)) {
    ENVOY_LOG(debug, "reverse_tunnel: fd {} has a ping unanswered or missed; not onboarding it.",
              fd);
    return TunnelOnboardingResult::NotParked;
  }
  // Copied, since the call can close the socket and erase its entry.
  const std::string node_id = node_it->second;

  onboarding_slot_.emplace(OnboardingSlot{fd});
  Cleanup disarm_slot([this]() { onboarding_slot_.reset(); });
  const TunnelOnboardingResult result = onboarding.onboardTunnel(node_id);
  if (!onboarding_slot_->taken) {
    // A connection the pool opened without the socket fails its connect.
    return result == TunnelOnboardingResult::Onboarded ? TunnelOnboardingResult::ConnectFailed
                                                       : result;
  }
  return result == TunnelOnboardingResult::Onboarded ? result
                                                     : TunnelOnboardingResult::ConnectFailed;
}

Network::ConnectionSocketPtr
UpstreamSocketManager::takeOnboardingSocket(const std::string& node_id) {
  if (!onboarding_slot_.has_value() || onboarding_slot_->fd < 0) {
    return nullptr;
  }
  const int fd = onboarding_slot_->fd;
  Cleanup empty_slot([this]() { onboarding_slot_->fd = -1; });

  // The socket may have closed since onboardSocket() checked it, and a host of another node must
  // never take it.
  const auto node_it = fd_to_node_map_.find(fd);
  const auto socket_it = fd_to_socket_it_map_.find(fd);
  if (node_it == fd_to_node_map_.end() || node_it->second != node_id ||
      socket_it == fd_to_socket_it_map_.end()) {
    ENVOY_LOG(debug, "reverse_tunnel: onboarding slot holds no parked socket of node {}.", node_id);
    return nullptr;
  }
  auto sockets_it = accepted_reverse_connections_.find(node_id);
  ASSERT(sockets_it != accepted_reverse_connections_.end());
  onboarding_slot_->taken = true;
  return checkOutSocket(node_id, sockets_it->second, socket_it->second, true /* onboarded */);
}

Network::ConnectionSocketPtr UpstreamSocketManager::checkOutSocket(
    const std::string& node_id, std::list<Network::ConnectionSocketPtr>& sockets,
    std::list<Network::ConnectionSocketPtr>::iterator socket_it, const bool onboarded) {
  Network::ConnectionSocketPtr socket(std::move(*socket_it));
  sockets.erase(socket_it);

  const int fd = socket->ioHandle().fdDoNotUse();
  // An onboarded socket stays counted until it closes, so a redial still lands on the worker
  // short of tunnels for its node.
  if (!onboarded && counted_idle_fds_.erase(fd) != 0) {
    decrementIdleCount(node_id);
  }
  // Both kinds of checkout leave the idle pool, so both leave the idle gauge, under the node's
  // record the gauge rose under. A reference, since this runs on every checkout.
  if (auto* extension = getUpstreamExtension()) {
    const auto cluster_it = node_to_cluster_map_.find(node_id);
    if (cluster_it != node_to_cluster_map_.end()) {
      extension->updateIdleSocketStats(
          cluster_it->second, false /* increment */, tenant_isolation_enabled_,
          /*emit_detailed_stats=*/!skip_detailed_stats_fds_.contains(fd));
    }
  }

  // The read event's callback refers to the list entry erased above.
  fd_to_event_map_.erase(fd);
  fd_to_timer_map_.erase(fd);
  fd_to_ping_send_timer_map_.erase(fd);
  fd_to_ping_interval_map_.erase(fd);
  fd_to_ping_misses_.erase(fd);
  fd_to_unanswered_pings_.erase(fd);
  fd_to_partial_ping_.erase(fd);
  fd_to_socket_it_map_.erase(fd);

  auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
  if (lifecycle_it != fd_to_lifecycle_info_.end()) {
    lifecycle_it->second.handed_off_to_upstream = true;
    if (auto extension = getUpstreamExtension()) {
      extension->emitSyntheticLifecycleLog(
          kLifecycleEventSocketHandoff, lifecycle_it->second, dispatcher_.timeSource(),
          AccessLog::AccessLogType::UpstreamPoolReady,
          onboarded ? kLifecycleHandoffKindOnboarded : kLifecycleHandoffKindPoolToUpstream);
    }
  }

  if (!onboarded) {
    auto start_time = findStartTime(fd);
    auto extension = getUpstreamExtension();
    if (extension && start_time.has_value()) {
      extension->updateUpgradeTime(*start_time, dispatcher_.timeSource().monotonicTime());
    }
  }
  fd_to_start_time_map_.erase(fd);

  return socket;
}

std::string UpstreamSocketManager::getNodeWithSocket(const std::string& key) {
  ENVOY_LOG(trace, "reverse_tunnel: getNodeWithSocket() called with key: {}.", key);
  const bool exclude_draining =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.reverse_tunnel_listener_drain");

  // Check if key exists as a cluster ID by looking at cluster_to_node_info_map_.
  auto cluster_it = cluster_to_node_info_map_.find(key);
  if (cluster_it != cluster_to_node_info_map_.end() && !cluster_it->second.nodes.empty()) {
    // Preserve the existing preference for idle sockets in either mode. With the guard disabled,
    // fall back to plain round-robin when every socket is in use, including draining nodes.
    // With it enabled, only non-draining connections make a node eligible.
    auto& cluster_info = cluster_it->second;
    const auto& nodes = cluster_info.nodes;
    const size_t start = cluster_info.round_robin_index % nodes.size();
    size_t selected = nodes.size();
    for (size_t i = 0; i < nodes.size(); ++i) {
      const size_t candidate = (start + i) % nodes.size();
      if (exclude_draining && !hasSelectableSocketsForNode(nodes[candidate])) {
        continue;
      }
      if (selected == nodes.size()) {
        selected = candidate;
      }
      const auto sockets_it = accepted_reverse_connections_.find(nodes[candidate]);
      if (sockets_it != accepted_reverse_connections_.end() && !sockets_it->second.empty()) {
        selected = candidate;
        break;
      }
    }
    if (selected == nodes.size()) {
      return {};
    }
    cluster_info.round_robin_index = (selected + 1) % nodes.size();
    ENVOY_LOG(debug, "reverse_tunnel: key '{}' is a cluster ID; returning node {} via round-robin.",
              key, nodes[selected]);
    return nodes[selected];
  }

  if (exclude_draining &&
      (cluster_it != cluster_to_node_info_map_.end() ||
       (!hasSelectableSocketsForNode(key) && node_to_cluster_map_.contains(key)))) {
    return {};
  }

  // Key not found in cluster map, treat it as a node ID and return it directly.
  ENVOY_LOG(trace, "reverse_tunnel: key '{}' treated as node ID; returning as-is.", key);
  return key;
}

std::string UpstreamSocketManager::getClusterForNode(absl::string_view node_id) const {
  const auto it = node_to_cluster_map_.find(node_id);
  return it != node_to_cluster_map_.end() ? it->second : std::string();
}

const ReverseTunnelLifecycleInfo* UpstreamSocketManager::getLifecycleInfo(int fd) const {
  auto it = fd_to_lifecycle_info_.find(fd);
  return it != fd_to_lifecycle_info_.end() ? &it->second : nullptr;
}

void UpstreamSocketManager::setCloseReason(int fd, absl::string_view close_reason) {
  auto it = fd_to_lifecycle_info_.find(fd);
  if (it != fd_to_lifecycle_info_.end()) {
    it->second.close_reason = std::string(close_reason);
  }
}

void UpstreamSocketManager::markUpstreamLifecycleFilterAttached(int fd) {
  auto it = fd_to_lifecycle_info_.find(fd);
  if (it != fd_to_lifecycle_info_.end()) {
    it->second.upstream_lifecycle_filter_attached = true;
  }
}

void UpstreamSocketManager::maybeEmitDeferredCloseLog(int fd, absl::string_view close_reason) {
  auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
  if (lifecycle_it == fd_to_lifecycle_info_.end()) {
    return;
  }

  auto& lifecycle = lifecycle_it->second;
  if (!close_reason.empty()) {
    lifecycle.close_reason = std::string(close_reason);
  }

  if (!lifecycle.socket_dead_notified) {
    return;
  }

  if (!lifecycle.close_log_emitted) {
    if (lifecycle.close_reason.empty()) {
      lifecycle.close_reason = std::string(kLifecycleCloseReasonExplicitClose);
    }
    if (auto* extension = getUpstreamExtension()) {
      extension->emitSyntheticLifecycleLog(kLifecycleEventTunnelClosed, lifecycle,
                                           dispatcher_.timeSource(), closeAccessLogType(lifecycle),
                                           {}, lifecycle.close_reason);
    }
    lifecycle.close_log_emitted = true;
  }

  if (lifecycle.socket_dead_notified) {
    fd_to_lifecycle_info_.erase(lifecycle_it);
  }
}

bool UpstreamSocketManager::hasAnySocketsForNode(const std::string& node_id) {
  auto it = node_to_active_fd_count_.find(node_id);
  return it != node_to_active_fd_count_.end() && it->second > 0;
}

bool UpstreamSocketManager::hasSelectableSocketsForNode(const std::string& node_id) const {
  const auto it = node_to_selectable_fd_count_.find(node_id);
  return it != node_to_selectable_fd_count_.end() && it->second > 0;
}

void UpstreamSocketManager::markSocketDraining(int fd) {
  // Track the lifecycle in either mode so a runtime toggle can change selection immediately.
  const auto node_it = fd_to_node_map_.find(fd);
  if (node_it == fd_to_node_map_.end() || !draining_fds_.insert(fd).second) {
    return;
  }

  auto count_it = node_to_selectable_fd_count_.find(node_it->second);
  ASSERT(count_it != node_to_selectable_fd_count_.end() && count_it->second > 0);
  if (--count_it->second == 0) {
    node_to_selectable_fd_count_.erase(count_it);
  }
}

void UpstreamSocketManager::markSocketDead(const int fd) {
  ENVOY_LOG(trace, "reverse_tunnel: markSocketDead called for fd {}.", fd);

  auto node_it = fd_to_node_map_.find(fd);
  if (node_it == fd_to_node_map_.end()) {
    ENVOY_LOG(warn, "reverse_tunnel: fd {} not found in fd_to_node_map_.", fd);
    return;
  }
  const std::string node_id = node_it->second;

  ReverseTunnelLifecycleInfo lifecycle;
  auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
  if (lifecycle_it != fd_to_lifecycle_info_.end()) {
    lifecycle_it->second.socket_dead_notified = true;
    lifecycle = lifecycle_it->second;
  } else {
    lifecycle.node_id = node_id;
    lifecycle.worker = dispatcher_.name();
    lifecycle.fd = fd;
  }

  // Get cluster_id from fd_to_cluster_map_. We use the fd_to_cluster_map_ to get the cluster_id
  // and not the cluster_to_node_info_map_ because the node might have changed clusters before the
  // socket is marked dead, but the FD will always be tied to the same cluster in
  // fd_to_cluster_map_.
  std::string cluster_id;
  auto cluster_it = fd_to_cluster_map_.find(fd);
  if (cluster_it == fd_to_cluster_map_.end()) {
    ENVOY_LOG(warn, "reverse_tunnel: fd {} not found in fd_to_cluster_map_.", fd);
    // Try to get cluster_id from node_to_cluster_map_ as fallback.
    auto node_cluster_it = node_to_cluster_map_.find(node_id);
    if (node_cluster_it != node_to_cluster_map_.end()) {
      cluster_id = node_cluster_it->second;
    }
  } else {
    cluster_id = cluster_it->second;
  }
  ENVOY_LOG(debug, "reverse_tunnel: found node '{}' cluster '{}' for fd: {}", node_id, cluster_id,
            fd);
  if (lifecycle.cluster_id.empty()) {
    lifecycle.cluster_id = cluster_id;
  }

  // Remove FD from tracking maps before checking remaining sockets.
  markSocketDraining(fd);
  draining_fds_.erase(fd);
  fd_to_node_map_.erase(fd);
  fd_to_cluster_map_.erase(fd);
  fd_to_ping_misses_.erase(fd);
  fd_to_unanswered_pings_.erase(fd);
  fd_to_partial_ping_.erase(fd);

  // Decrement the active FD counter for the node.
  auto count_it = node_to_active_fd_count_.find(node_id);
  if (count_it != node_to_active_fd_count_.end()) {
    ASSERT(count_it->second > 0);
    if (--count_it->second == 0) {
      node_to_active_fd_count_.erase(count_it);
    }
  }

  const bool defer_close_log = lifecycle.handed_off_to_upstream &&
                               lifecycle.upstream_lifecycle_filter_attached &&
                               !lifecycle.close_log_emitted && lifecycle.close_reason.empty();
  auto* extension = getUpstreamExtension();
  if (extension != nullptr) {
    extension->reportDisconnection(node_id, cluster_id, fd);
  }

  // An idle socket and an onboarded one hold a rebalance count until they close.
  if (counted_idle_fds_.erase(fd) != 0) {
    decrementIdleCount(node_id);
  }

  // Determine if this is an idle or used socket via O(1) iterator lookup.
  auto socket_it = fd_to_socket_it_map_.find(fd);
  if (socket_it != fd_to_socket_it_map_.end()) {
    // Found in idle pool — erase from list and clean up timers/events.
    ENVOY_LOG(debug, "reverse_tunnel: marking idle socket dead. node: {} cluster: {} fd: {}.",
              node_id, cluster_id, fd);
    ::shutdown(fd, ENVOY_SHUT_RDWR);
    accepted_reverse_connections_[node_id].erase(socket_it->second);
    fd_to_socket_it_map_.erase(socket_it);
    if (extension != nullptr) {
      extension->updateIdleSocketStats(
          getClusterForNode(node_id), false /* increment */, tenant_isolation_enabled_,
          /*emit_detailed_stats=*/!skip_detailed_stats_fds_.contains(fd));
    }

    fd_to_event_map_.erase(fd);
    fd_to_timer_map_.erase(fd);
    fd_to_ping_send_timer_map_.erase(fd);
    fd_to_ping_interval_map_.erase(fd);

    // Update the cx_idle_expire_time_ histogram with this info.
    auto start_time = findStartTime(fd);
    auto extension = getUpstreamExtension();
    if (extension && start_time.has_value()) {
      extension->updateIdleExpireTime(*start_time, dispatcher_.timeSource().monotonicTime());
    }
    fd_to_start_time_map_.erase(fd);

  } else {
    // FD not found in idle pool, this is a used socket.
    // The socket will be closed by the owning UpstreamReverseConnectionIOHandle.
    ENVOY_LOG(debug, "reverse_tunnel: marking used socket dead. node: {} cluster: {} fd: {}.",
              node_id, cluster_id, fd);
  }

  const bool skip_detailed_stats = skip_detailed_stats_fds_.erase(fd) != 0;

  // Update Envoy's stats system.
  if (extension != nullptr) {
    extension->updateConnectionStats(node_id, cluster_id, false /* decrement */,
                                     tenant_isolation_enabled_,
                                     /*emit_detailed_stats=*/!skip_detailed_stats);
    if (!defer_close_log && !lifecycle.close_log_emitted) {
      if (lifecycle.close_reason.empty()) {
        lifecycle.close_reason = std::string(kLifecycleCloseReasonExplicitClose);
      }
      extension->emitSyntheticLifecycleLog(kLifecycleEventTunnelClosed, lifecycle,
                                           dispatcher_.timeSource(), closeAccessLogType(lifecycle),
                                           {}, lifecycle.close_reason);
      lifecycle.close_log_emitted = true;
      if (lifecycle_it != fd_to_lifecycle_info_.end()) {
        lifecycle_it->second.close_log_emitted = true;
      }
    }

    ENVOY_LOG(trace, "reverse_tunnel: decremented stats registry for node '{}' cluster '{}'.",
              node_id, cluster_id);
  }

  // Only clean up node-to-cluster mappings if this node has no remaining sockets (idle or used).
  if (!hasAnySocketsForNode(node_id)) {
    ENVOY_LOG(debug,
              "reverse_tunnel: node '{}' has no remaining sockets, cleaning up cluster mappings.",
              node_id);
    cleanStaleNodeEntry(node_id);
  } else {
    ENVOY_LOG(trace, "reverse_tunnel: node '{}' still has remaining sockets, keeping in maps.",
              node_id);
  }

  if (lifecycle_it != fd_to_lifecycle_info_.end() &&
      (!defer_close_log || lifecycle_it->second.close_log_emitted)) {
    fd_to_lifecycle_info_.erase(lifecycle_it);
  }
}

void UpstreamSocketManager::cleanStaleNodeEntry(const std::string& node_id) {
  // Clean the given node ID if there are no active sockets.
  if (accepted_reverse_connections_.contains(node_id) &&
      !accepted_reverse_connections_[node_id].empty()) {
    ENVOY_LOG(trace, "reverse_tunnel: found {} active sockets for node {}.",
              accepted_reverse_connections_[node_id].size(), node_id);
    return;
  }
  ENVOY_LOG(debug, "reverse_tunnel: cleaning stale node entry for node {}.", node_id);

  // Check if given node-id is present in node_to_cluster_map_. If present,
  // fetch the corresponding cluster-id and remove the node from the cluster's node list.
  const auto& node_itr = node_to_cluster_map_.find(node_id);
  if (node_itr != node_to_cluster_map_.end()) {
    const auto& cluster_itr = cluster_to_node_info_map_.find(node_itr->second);
    if (cluster_itr != cluster_to_node_info_map_.end()) {
      auto& nodes = cluster_itr->second.nodes;
      const auto& node_entry_itr = find(nodes.begin(), nodes.end(), node_id);

      if (node_entry_itr != nodes.end()) {
        ENVOY_LOG(trace, "reverse_tunnel: removing stale node {} from cluster {}.", node_id,
                  cluster_itr->first);
        nodes.erase(node_entry_itr);

        // If the cluster has no more nodes, remove the entire cluster entry.
        if (nodes.empty()) {
          ENVOY_LOG(trace, "reverse_tunnel: removing empty cluster {}.", cluster_itr->first);
          cluster_to_node_info_map_.erase(cluster_itr);
        }
      }
    }
    node_to_cluster_map_.erase(node_itr);
  }

  // Remove empty node entry from accepted_reverse_connections_.
  accepted_reverse_connections_.erase(node_id);
}

void UpstreamSocketManager::onPingResponse(Network::IoHandle& io_handle) {
  const int fd = io_handle.fdDoNotUse();
  // The hand-off removes this socket's read event and per-fd state, so onboarding refuses the
  // socket until this read is done with them.
  const int previous_fd_in_ping_read = fd_in_ping_read_;
  fd_in_ping_read_ = fd;
  Cleanup restore_fd_in_ping_read(
      [this, previous_fd_in_ping_read]() { fd_in_ping_read_ = previous_fd_in_ping_read; });
  // An emulated edge event drops Read each time it fires, and nothing else re-registers this
  // event, so re-register it after each read that leaves the socket open. The lookup skips a
  // socket a miss just closed. This is a no-op on native edge.
  auto rearm_read_event = [&]() {
    if (auto event_it = fd_to_event_map_.find(fd); event_it != fd_to_event_map_.end()) {
      event_it->second->registerEventIfEmulatedEdge(Event::FileReadyType::Read);
    }
  };

  const uint64_t ping_size = ReverseConnectionUtility::PING_MESSAGE.size();
  Buffer::OwnedImpl buffer;
  if (auto partial_it = fd_to_partial_ping_.find(fd); partial_it != fd_to_partial_ping_.end()) {
    buffer.add(partial_it->second);
    fd_to_partial_ping_.erase(partial_it);
  }
  // Responses that arrive together raise one edge event, so one read takes all of them, up to far
  // more than a socket is sent pings for. A native edge raises no event for bytes left past the
  // cap, so they wait for the next bytes to arrive.
  constexpr uint64_t kMaxPingReadBytes = 16 * 1024;
  Api::IoCallUint64Result result = io_handle.read(buffer, std::make_optional(kMaxPingReadBytes));
  // An edge raised by bytes an earlier read already took finds nothing to read.
  if (result.wouldBlock()) {
    if (buffer.length() > 0) {
      fd_to_partial_ping_[fd] = buffer.toString();
    }
    rearm_read_event();
    return;
  }
  if (!result.ok()) {
    ENVOY_LOG(debug, "reverse_tunnel: Read error on FD: {}: error - {}", fd,
              result.err_->getErrorDetails());
    if (auto* ext = getUpstreamExtension()) {
      ext->idleCloseStats().idle_read_error_.inc();
    }
    setCloseReason(fd, kLifecycleCloseReasonIdleReadError);
    markSocketDead(fd);
    return;
  }

  // In this case, there is no read error, but the socket has been closed by the remote.
  // peer in a graceful manner, unlike a connection refused, or a reset.
  if (result.return_value_ == 0) {
    ENVOY_LOG(debug, "reverse_tunnel: FD: {}: reverse connection closed", fd);
    if (auto* ext = getUpstreamExtension()) {
      ext->idleCloseStats().idle_peer_close_.inc();
    }
    setCloseReason(fd, kLifecycleCloseReasonIdlePeerClose);
    markSocketDead(fd);
    return;
  }

  using RpingPrefixMatch = ReverseConnectionUtility::RpingPrefixMatch;
  uint64_t responses = 0;
  RpingPrefixMatch match = RpingPrefixMatch::PartialPrefix;
  while (buffer.length() > 0) {
    const uint64_t front_size = std::min(buffer.length(), ping_size);
    match = ReverseConnectionUtility::classifyRpingPrefix(
        absl::string_view(static_cast<const char*>(buffer.linearize(front_size)), front_size));
    if (match != RpingPrefixMatch::Complete) {
      break;
    }
    buffer.drain(ping_size);
    ++responses;
  }
  if (responses > 0) {
    ENVOY_LOG(trace, "reverse_tunnel: received {} ping responses. fd: {}.", responses, fd);
    fd_to_timer_map_[fd]->disableTimer();
    // Reset miss counter on success, unless unexpected bytes follow in this read, so a peer that
    // pads every response still reaches the threshold.
    if (match != RpingPrefixMatch::NotRping) {
      fd_to_ping_misses_.erase(fd);
    }
    if (auto unanswered_it = fd_to_unanswered_pings_.find(fd);
        unanswered_it != fd_to_unanswered_pings_.end()) {
      if (unanswered_it->second <= responses) {
        fd_to_unanswered_pings_.erase(unanswered_it);
      } else {
        unanswered_it->second -= responses;
      }
    }
    if (auto* ext = getUpstreamExtension()) {
      auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
      if (lifecycle_it != fd_to_lifecycle_info_.end()) {
        ext->emitSyntheticLifecycleLog(kLifecycleEventIdlePingAck, lifecycle_it->second,
                                       dispatcher_.timeSource(),
                                       AccessLog::AccessLogType::TcpUpstreamConnected);
      }
    }
  }
  if (match == RpingPrefixMatch::NotRping) {
    ENVOY_LOG(debug, "reverse_tunnel: response is not RPING. fd: {}.", fd);
    // Treat as a miss, after the whole responses before it; do not immediately kill unless
    // threshold crossed. Nothing after the bytes can be read as a response, so the rest of the
    // read goes with them.
    onPingMiss(fd, true /* unexpected_data */);
    rearm_read_event();
    return;
  }
  if (buffer.length() > 0) {
    fd_to_partial_ping_[fd] = buffer.toString();
  }
  if (responses == 0) {
    ENVOY_LOG(debug, "reverse_tunnel: FD: {}: no complete ping data yet", fd);
    rearm_read_event();
    return;
  }

  // Re-arm the per-connection send timer with jitter.
  rearmPingSendTimer(fd);
  // Nothing below reads the socket's per-fd state but the re-arm's lookup, which skips an erased
  // event, so onboarding on an answered ping can hand the socket over from here.
  fd_in_ping_read_ = previous_fd_in_ping_read;
  rearm_read_event();
}

void UpstreamSocketManager::sendPingForConnection(int fd) {
  auto node_it = fd_to_node_map_.find(fd);
  if (node_it == fd_to_node_map_.end()) {
    ENVOY_LOG(debug, "reverse_tunnel: sendPingForConnection: fd {} not found in fd_to_node_map_.",
              fd);
    return;
  }
  const std::string& node_id = node_it->second;

  auto socket_it = fd_to_socket_it_map_.find(fd);
  if (socket_it == fd_to_socket_it_map_.end()) {
    ENVOY_LOG(debug, "reverse_tunnel: sendPingForConnection: fd {} not found in idle pool.", fd);
    return;
  }
  Network::ConnectionSocket* socket_ptr = socket_it->second->get();

  auto buffer = ::Envoy::Extensions::Bootstrap::ReverseConnection::ReverseConnectionUtility::
      createPingResponse();

  auto interval_it = fd_to_ping_interval_map_.find(fd);
  if (interval_it == fd_to_ping_interval_map_.end()) {
    IS_ENVOY_BUG(fmt::format("reverse_tunnel: no ping interval for fd {}", fd));
    markSocketDead(fd);
    return;
  }
  const auto ping_response_timeout =
      std::max(std::chrono::milliseconds(1), interval_it->second / 2);
  fd_to_timer_map_[fd]->enableTimer(ping_response_timeout);

  while (buffer->length() > 0) {
    Api::IoCallUint64Result result = socket_ptr->ioHandle().write(*buffer);
    ENVOY_LOG(trace, "reverse_tunnel: node:{} FD:{}: sending ping request. return_value: {}",
              node_id, fd, result.return_value_);
    if (result.return_value_ == 0) {
      ENVOY_LOG(trace, "reverse_tunnel: node:{} FD:{}: sending ping rc {}, error - {}", node_id, fd,
                result.return_value_, result.err_->getErrorDetails());
      if (result.err_->getErrorCode() != Api::IoError::IoErrorCode::Again) {
        ENVOY_LOG(error, "reverse_tunnel: node:{} FD:{}: failed to send ping", node_id, fd);
        if (auto* ext = getUpstreamExtension()) {
          ext->idleCloseStats().idle_ping_write_failure_.inc();
        }
        setCloseReason(fd, kLifecycleCloseReasonIdlePingWriteFailure);
        markSocketDead(fd);
        return;
      }
    }
  }
  ++fd_to_unanswered_pings_[fd];

  if (auto* ext = getUpstreamExtension()) {
    auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
    if (lifecycle_it != fd_to_lifecycle_info_.end()) {
      ext->emitSyntheticLifecycleLog(kLifecycleEventIdlePingSent, lifecycle_it->second,
                                     dispatcher_.timeSource(),
                                     AccessLog::AccessLogType::TcpUpstreamConnected);
    }
  }
}

void UpstreamSocketManager::onPingTimeout(const int fd) {
  onPingMiss(fd, false /* unexpected_data */);
}

void UpstreamSocketManager::onPingMiss(const int fd, const bool unexpected_data) {
  ENVOY_LOG(debug, "reverse_tunnel: ping timeout or invalid ping. fd: {}.", fd);
  // Increment miss count and evaluate threshold.
  PingMisses& ping_misses = fd_to_ping_misses_[fd];
  const uint32_t misses = ++ping_misses.count;
  ping_misses.unexpected_data |= unexpected_data;
  ENVOY_LOG(trace, "reverse_tunnel: miss count {}. fd: {}.", misses, fd);
  if (misses >= miss_threshold_) {
    ENVOY_LOG(debug, "reverse_tunnel: fd {} exceeded miss threshold {}; marking dead.", fd,
              miss_threshold_);
    const bool closed_for_unexpected_data = ping_misses.unexpected_data;
    if (auto* ext = getUpstreamExtension()) {
      auto& stats = ext->idleCloseStats();
      (closed_for_unexpected_data ? stats.idle_unexpected_data_ : stats.idle_ping_timeout_).inc();
      auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
      if (lifecycle_it != fd_to_lifecycle_info_.end()) {
        ext->emitSyntheticLifecycleLog(kLifecycleEventIdlePingTimeout, lifecycle_it->second,
                                       dispatcher_.timeSource(),
                                       AccessLog::AccessLogType::TcpUpstreamConnected, {}, {},
                                       {{"miss_count", std::to_string(misses)}});
      }
    }
    fd_to_ping_misses_.erase(fd);
    setCloseReason(fd, closed_for_unexpected_data ? kLifecycleCloseReasonIdleUnexpectedData
                                                  : kLifecycleCloseReasonIdlePingTimeout);
    markSocketDead(fd);
  } else {
    // Below threshold: re-arm send timer for the next ping cycle.
    if (auto* ext = getUpstreamExtension()) {
      auto lifecycle_it = fd_to_lifecycle_info_.find(fd);
      if (lifecycle_it != fd_to_lifecycle_info_.end()) {
        ext->emitSyntheticLifecycleLog(kLifecycleEventIdlePingMiss, lifecycle_it->second,
                                       dispatcher_.timeSource(),
                                       AccessLog::AccessLogType::TcpUpstreamConnected, {}, {},
                                       {{"miss_count", std::to_string(misses)}});
      }
    }
    rearmPingSendTimer(fd);
  }
}

uint64_t UpstreamSocketManager::pingIntervalWithJitterMs(std::chrono::milliseconds ping_interval) {
  // 15% upward jitter, matching the HTTP/2 keepalive pattern.
  constexpr uint64_t jitter_percent = 15;
  const uint64_t interval_ms = static_cast<uint64_t>(std::max<int64_t>(1, ping_interval.count()));
  return ReverseConnectionUtility::addJitter(interval_ms, jitter_percent, *random_generator_);
}

void UpstreamSocketManager::rearmPingSendTimer(int fd) {
  auto send_it = fd_to_ping_send_timer_map_.find(fd);
  if (send_it == fd_to_ping_send_timer_map_.end()) {
    return;
  }
  auto interval_it = fd_to_ping_interval_map_.find(fd);
  if (interval_it == fd_to_ping_interval_map_.end()) {
    IS_ENVOY_BUG(fmt::format("reverse_tunnel: no ping interval for fd {}", fd));
    markSocketDead(fd);
    return;
  }
  send_it->second->enableTimer(
      std::chrono::milliseconds(pingIntervalWithJitterMs(interval_it->second)));
}

UpstreamSocketManager::~UpstreamSocketManager() {
  ENVOY_LOG(debug, "reverse_tunnel: destructor called.");

  {
    absl::WriterMutexLock lock(UpstreamSocketManager::socket_manager_lock);
    auto it = std::find(socket_managers_.begin(), socket_managers_.end(), this);
    if (it != socket_managers_.end()) {
      socket_managers_.erase(it);
    }
  }

  // Clean up all active file events and timers first.
  for (auto& [fd, event] : fd_to_event_map_) {
    ENVOY_LOG(trace, "reverse_tunnel: cleaning up file event. fd: {}.", fd);
    event.reset(); // This will cancel the file event.
  }
  fd_to_event_map_.clear();

  for (auto& [fd, timer] : fd_to_timer_map_) {
    ENVOY_LOG(trace, "reverse_tunnel: cleaning up timeout timer. fd: {}.", fd);
    timer.reset();
  }
  fd_to_timer_map_.clear();

  for (auto& [fd, timer] : fd_to_ping_send_timer_map_) {
    ENVOY_LOG(trace, "reverse_tunnel: cleaning up send timer. fd: {}.", fd);
    timer.reset();
  }
  fd_to_ping_send_timer_map_.clear();
  skip_detailed_stats_fds_.clear();
  fd_to_ping_interval_map_.clear();

  // Emit any deferred close logs before tearing down. If a lifecycle filter never reported
  // a close reason (e.g., connection destroyed without firing callbacks), we emit the
  // tunnel_closed log here with a fallback reason to avoid permanently losing the entry.
  if (extension_ != nullptr) {
    for (auto& [fd, lifecycle] : fd_to_lifecycle_info_) {
      if (!lifecycle.close_log_emitted) {
        if (lifecycle.close_reason.empty()) {
          lifecycle.close_reason = std::string(kLifecycleCloseReasonExplicitClose);
        }
        extension_->emitSyntheticLifecycleLog(
            kLifecycleEventTunnelClosed, lifecycle, dispatcher_.timeSource(),
            closeAccessLogType(lifecycle), {}, lifecycle.close_reason);
        lifecycle.close_log_emitted = true;
      }
    }
  }

  // Null out extension before cleanup to avoid calling into a potentially-destroyed
  // ReverseTunnelAcceptorExtension during TLS teardown.
  extension_ = nullptr;

  // Now mark all sockets as dead.
  std::vector<int> fds_to_cleanup;
  for (const auto& [fd, node_id] : fd_to_node_map_) {
    fds_to_cleanup.push_back(fd);
  }

  for (int fd : fds_to_cleanup) {
    ENVOY_LOG(trace, "reverse_tunnel: marking socket dead in destructor. fd: {}.", fd);
    markSocketDead(fd);
  }

  // Clear any remaining fd mappings.
  fd_to_node_map_.clear();
  fd_to_cluster_map_.clear();
  fd_to_lifecycle_info_.clear();
  fd_to_socket_it_map_.clear();
}

OptRef<const MonotonicTime> UpstreamSocketManager::findStartTime(int fd) const {
  auto it = fd_to_start_time_map_.find(fd);
  if (it == fd_to_start_time_map_.end()) {
    ENVOY_LOG(error, "reverse_tunnel: findStartTime: fd {} not found in fd_to_start_time_map_.",
              fd);
    return {};
  }
  return it->second;
}

} // namespace ReverseConnection.
} // namespace Bootstrap.
} // namespace Extensions.
} // namespace Envoy.
