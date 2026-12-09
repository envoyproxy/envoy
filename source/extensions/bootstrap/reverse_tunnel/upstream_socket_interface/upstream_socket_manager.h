#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <optional>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/network/io_handle.h"
#include "envoy/network/socket.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/logger.h"
#include "source/common/common/random_generator.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/tunnel_onboarding.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_lifecycle_info.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/tunnel_onboarding_config.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

// Forward declarations
class ReverseTunnelAcceptorExtension;

/**
 * Thread-local socket manager for upstream reverse connections.
 */
class UpstreamSocketManager : public ThreadLocal::ThreadLocalObject,
                              public Logger::Loggable<Logger::Id::filter> {
  // Friend class for testing
  friend class TestUpstreamSocketManager;
  friend class TestUpstreamSocketManagerRebalancing;

public:
  UpstreamSocketManager(Event::Dispatcher& dispatcher,
                        ReverseTunnelAcceptorExtension* extension = nullptr);

  ~UpstreamSocketManager() override;

  /**
   * Add accepted connection to socket manager.
   * @param node_id node_id of initiating node.
   * @param cluster_id cluster_id of receiving cluster.
   * @param socket the socket to be added.
   * @param ping_interval the interval at which ping keepalives are sent.
   * @param rebalanced true if adding socket after rebalancing.
   * @param tenant_id tenant identifier supplied by the peer.
   * @param initiator_worker_id the initiator worker (dispatcher name) that opened the tunnel.
   * @param initiator_connection_id the initiator's per-connection identifier.
   * @param counted_for_rebalancing true if the picker already reserved a count for this socket.
   * @param onboarding the accepting listener's onboarding config, or nullptr if it does not
   *        onboard. A socket with one onboards at its first answered RPING echo, and its RPING
   *        timers use the config's millisecond interval rather than ping_interval.
   */
  void addConnectionSocket(const std::string& node_id, const std::string& cluster_id,
                           Network::ConnectionSocketPtr socket,
                           const std::chrono::seconds& ping_interval, bool rebalanced = true,
                           absl::string_view tenant_id = {},
                           absl::string_view initiator_worker_id = {},
                           absl::string_view initiator_connection_id = {},
                           bool counted_for_rebalancing = false,
                           TunnelOnboardingConfigConstSharedPtr onboarding = nullptr);

  /**
   * Returns true if a new reverse connection can be accepted for the given node, scoped by tenant
   * when tenant isolation is enabled.
   * @param node_id the node ID to check.
   * @param tenant_id the tenant ID to check.
   * @return true if a new reverse connection can be accepted, false otherwise.
   */
  bool canAcceptConnection(absl::string_view node_id, absl::string_view tenant_id) const;

  /**
   * Hand off a socket to this socket manager's dispatcher.
   * Used for cross-thread rebalancing of reverse connection sockets.
   * @param node_id node_id of initiating node.
   * @param cluster_id cluster_id of receiving cluster.
   * @param socket the socket to be added.
   * @param ping_interval the interval at which ping keepalives are sent.
   * @param tenant_id tenant identifier supplied by the peer.
   * @param initiator_worker_id the initiator worker (dispatcher name) that opened the tunnel.
   * @param initiator_connection_id the initiator's per-connection identifier.
   * @param onboarding the accepting listener's onboarding config, or nullptr.
   */
  void handoffSocketToWorker(const std::string& node_id, const std::string& cluster_id,
                             Network::ConnectionSocketPtr socket,
                             const std::chrono::seconds& ping_interval,
                             absl::string_view tenant_id = {},
                             absl::string_view initiator_worker_id = {},
                             absl::string_view initiator_connection_id = {},
                             TunnelOnboardingConfigConstSharedPtr onboarding = nullptr);

  /**
   * Get an available reverse connection socket.
   * @param node_id the node ID to get a socket for.
   * @return the connection socket, or nullptr if none available.
   */
  Network::ConnectionSocketPtr getConnectionSocket(const std::string& node_id);

  /**
   * Hand a parked socket to onboarding on this worker. While the call runs, the socket sits in
   * this manager's onboarding slot, and a connect through ReverseTunnelAcceptor::socket() takes a
   * socket only from there. The slot is disarmed before this returns.
   *
   * A socket whose ping awaits its response is refused, since the response would reach the HTTP/2
   * codec, so the caller hands a socket over once its ping is answered. A call made while another
   * runs on this worker is refused. A socket the connect took belongs to its connection, so the
   * caller uses neither the socket's IO handle nor a reference to it after the call.
   * @param fd the FD of the parked socket.
   * @param onboarding the cluster that turns the socket into a pooled connection.
   * @return Onboarded if the pool's connect took the socket, or why it did not.
   */
  TunnelOnboardingResult onboardSocket(int fd, TunnelOnboarding& onboarding);

  /**
   * @return true while onboardSocket() runs on this worker.
   */
  bool onboardingSlotArmed() const { return onboarding_slot_.has_value(); }

  /**
   * @return true while onboardSocket() runs and a connect has taken its socket.
   */
  bool onboardingSlotTaken() const {
    return onboarding_slot_.has_value() && onboarding_slot_->taken;
  }

  /**
   * Take the socket in the onboarding slot if its node is node_id, and empty the slot either way.
   * The socket keeps its rebalance count until it closes, and its hand-off is logged as onboarded.
   * @param node_id the node of the host whose connection is connecting.
   * @return the socket, or nullptr if the slot is empty or holds another node's socket.
   */
  Network::ConnectionSocketPtr takeOnboardingSocket(const std::string& node_id);

  /**
   * @param node_id the node ID to check.
   * @return true if this worker holds an onboarded socket of the node.
   */
  bool hasOnboardedSockets(const std::string& node_id) const {
    return node_to_onboarded_count_.contains(node_id);
  }

  /**
   * Mark connection socket dead and remove from internal maps.
   * @param fd the FD for the socket to be marked dead.
   */
  void markSocketDead(const int fd);

  /**
   * Exclude a socket from new stream selection without changing its lifetime or ownership.
   * @param fd the FD for the socket that is draining.
   */
  void markSocketDraining(int fd);

  /**
   * @return lifecycle metadata for a tracked reverse-tunnel socket, or nullptr if none exists.
   */
  const ReverseTunnelLifecycleInfo* getLifecycleInfo(int fd) const;

  /**
   * Update the close reason attached to a tracked reverse-tunnel socket.
   */
  void setCloseReason(int fd, absl::string_view close_reason);

  /**
   * Mark that a handed-off upstream connection has the lifecycle filter attached and can emit its
   * own close log once the real close reason is known.
   */
  void markUpstreamLifecycleFilterAttached(int fd);

  /**
   * Emit the deferred close log for a handed-off socket once the connection filter has learned the
   * final close reason.
   */
  void maybeEmitDeferredCloseLog(int fd, absl::string_view close_reason);

  /**
   * Send a ping keepalive for a single reverse connection.
   * @param fd the file descriptor of the connection to ping.
   */
  void sendPingForConnection(int fd);

  /**
   * Clean up stale node entries when no active sockets remain.
   * @param node_id the node ID to clean up.
   */
  void cleanStaleNodeEntry(const std::string& node_id);

  /**
   * Handle ping response from a reverse connection.
   * @param io_handle the IO handle for the socket that sent the ping response.
   */
  void onPingResponse(Network::IoHandle& io_handle);

  /**
   * Handle ping response timeout for a specific socket.
   * Increments miss count and marks socket dead if threshold reached.
   * @param fd the file descriptor whose ping timed out.
   */
  void onPingTimeout(int fd);

  /**
   * Set the miss threshold (consecutive misses before marking a socket dead).
   * @param threshold minimum value 1.
   */
  void setMissThreshold(uint32_t threshold) { miss_threshold_ = std::max<uint32_t>(1, threshold); }
  void setTenantIsolationEnabled(bool enabled) { tenant_isolation_enabled_ = enabled; }
  void setMaxConnectionsPerNode(uint32_t max_connections_per_node) {
    max_connections_per_node_ = max_connections_per_node;
  }
  bool tenantIsolationEnabled() const { return tenant_isolation_enabled_; }

  /**
   * Get the upstream extension for stats integration.
   * @return pointer to the upstream extension or nullptr if not available.
   */
  ReverseTunnelAcceptorExtension* getUpstreamExtension() const { return extension_; }

  /**
   * Get a node that has a non-draining socket (idle or used) for the given key.
   * If the key is found in the cluster_to_node_info_map_, assume it is the cluster ID and return an
   * eligible node in that cluster in a round-robin manner, preferring nodes with an idle socket.
   * If none have idle sockets, return the next eligible node with a socket already in use.
   * Otherwise, treat the key as a node ID and check its eligibility if it is known to this worker.
   * @param key the cluster ID or node ID to lookup.
   * @return the node ID, empty if the known node or cluster has no non-draining sockets, or the key
   * itself if it cannot be resolved.
   */
  std::string getNodeWithSocket(const std::string& key);

  /**
   * Get the (tenant-scoped) cluster id this node belongs to, from the local node->cluster map.
   * @param node_id the tenant-scoped node id to look up.
   * @return the tenant-scoped cluster id, or empty if the node is not known to this worker.
   */
  std::string getClusterForNode(absl::string_view node_id) const;

  /**
   * Pick the least loaded socket manager across all worker threads for a given node.
   * @param node_id the node ID to find the least loaded manager for.
   * @param cluster_id the cluster ID for logging purposes.
   * @return reference to the least loaded socket manager.
   */
  UpstreamSocketManager& pickLeastLoadedSocketManager(const std::string& node_id,
                                                      const std::string& cluster_id);

  /**
   * Handle a go away event for a specific socket.
   * @param fd the file descriptor of the connection that sent the go away.
   */
  void onGoAway(int fd);

private:
  /**
   * Helper method to check if a node has any reverse connection sockets (idle or used).
   * @param node_id the node ID to check.
   * @return true if the node has any sockets, false otherwise.
   */
  bool hasAnySocketsForNode(const std::string& node_id);

  bool hasSelectableSocketsForNode(const std::string& node_id) const;

  /**
   * Compute the ping interval of a socket in milliseconds with 15% jitter applied. A socket whose
   * listener onboards uses its config's interval, and every other socket the worker's interval.
   * @param fd the file descriptor of the socket.
   * @return jittered interval in milliseconds.
   */
  uint64_t pingIntervalWithJitterMs(int fd);

  /**
   * @param fd the file descriptor of the socket.
   * @return how long a socket waits for its RPING echo, half its ping interval.
   */
  std::chrono::milliseconds pingResponseTimeout(int fd) const;

  /**
   * Onboard a parked socket after its echo answered an RPING, if its listener onboards, the node
   * keeps its other parked sockets on this worker and back-off holds nothing for it.
   * @param fd the file descriptor of the socket whose echo answered.
   * @return true if the socket left the idle pool, so the caller must not touch it again.
   */
  bool maybeOnboardSocket(int fd);

  /**
   * @return the parked sockets of onboarding listeners that are not draining, which this worker
   *         holds for the node, other than fd, whatever onboarding config each carries.
   */
  uint32_t otherOnboardingParkedSockets(const std::string& node_id, int fd) const;

  static absl::string_view onboardingResultName(TunnelOnboardingResult result);

  /**
   * Add delta to the node's count of parked onboarding sockets that are not draining.
   */
  void countOnboardingParked(const std::string& node_id, int delta);

  /**
   * @param cluster_name the responder cluster of an onboarding config.
   * @return the onboarding entry of the cluster on this worker, or nullptr if the worker has no
   * such cluster or it is not a reverse connection cluster.
   */
  TunnelOnboarding* findTunnelOnboarding(const std::string& cluster_name) const;

  /**
   * Account for the close of an onboarded socket, holding its back-off key if it failed.
   * @param fd the file descriptor of the closed socket.
   * @param node_id the node the socket belongs to.
   */
  void onOnboardedSocketClosed(int fd, const std::string& node_id);

  /**
   * Re-arm the per-connection ping send timer for the given fd with jitter.
   * No-op if the fd has no entry in fd_to_ping_send_timer_map_.
   * @param fd the file descriptor whose send timer to re-arm.
   */
  void rearmPingSendTimer(int fd);

  OptRef<const MonotonicTime> findStartTime(int fd) const;

  /**
   * Move an idle socket out of its node's list and record its hand-off. An onboarded socket keeps
   * its rebalance count and records no upgrade time, since no request has used it.
   * @param node_id the node ID the socket belongs to.
   * @param sockets the node's idle sockets.
   * @param socket_it the socket to check out.
   * @param onboarded true if onboarding takes the socket.
   * @return the socket.
   */
  Network::ConnectionSocketPtr
  checkOutSocket(const std::string& node_id, std::list<Network::ConnectionSocketPtr>& sockets,
                 std::list<Network::ConnectionSocketPtr>::iterator socket_it, bool onboarded);

  /**
   * Count a ping miss for an idle socket and close it once the miss threshold is reached.
   * @param fd the file descriptor that missed a ping.
   * @param unexpected_data true for a read that is not RPING, false for a response timeout.
   */
  void onPingMiss(int fd, bool unexpected_data);

  /**
   * Drop one idle socket of the node from node_to_conn_count_map_ under socket_manager_lock.
   * @param node_id the node ID whose socket left the idle pool.
   */
  void decrementIdleCount(const std::string& node_id);

  // Thread local dispatcher instance.
  Event::Dispatcher& dispatcher_;
  Random::RandomGeneratorPtr random_generator_;

  // Map of node IDs to connection sockets.
  absl::flat_hash_map<std::string, std::list<Network::ConnectionSocketPtr>>
      accepted_reverse_connections_;

  // Map from file descriptor to node ID. An entry is added when a reverse tunnel is accepted from a
  // node and is removed when the socket dies.
  absl::flat_hash_map<int, std::string> fd_to_node_map_;

  // Map from FD to its iterator in accepted_reverse_connections_, used to avoid linear scans.
  absl::flat_hash_map<int, std::list<Network::ConnectionSocketPtr>::iterator> fd_to_socket_it_map_;

  // Idle and onboarded sockets included in node_to_conn_count_map_. Listeners that skip rebalancing
  // bypass it.
  absl::flat_hash_set<int> counted_idle_fds_;

  // The socket onboardSocket() hands over, set only while it runs. fd is -1 once a take empties it.
  struct OnboardingSlot {
    int fd;
    bool taken{false};
  };
  std::optional<OnboardingSlot> onboarding_slot_;

  // Onboarding config of each parked socket whose listener onboards.
  absl::flat_hash_map<int, TunnelOnboardingConfigConstSharedPtr> fd_to_onboarding_config_;

  // What the close of an onboarded socket needs to tell whether it failed.
  struct OnboardedSocket {
    MonotonicTime onboarded_at;
    std::chrono::milliseconds failure_window;
    std::chrono::milliseconds backoff_duration;
    std::string backoff_key;
  };
  absl::flat_hash_map<int, OnboardedSocket> onboarded_sockets_;

  // Number of onboarded sockets this worker holds per node.
  absl::flat_hash_map<std::string, uint32_t> node_to_onboarded_count_;

  // Number of parked sockets of onboarding listeners that are not draining, per node, which the
  // per-worker floor reads at each answered echo.
  absl::flat_hash_map<std::string, uint32_t> node_to_onboarding_parked_count_;

  // Map from file descriptor to cluster ID. An entry is added when a reverse tunnel is accepted
  // from a node and is removed when the socket dies.
  absl::flat_hash_map<int, std::string> fd_to_cluster_map_;

  // Original reverse-tunnel identity and addressing metadata keyed by file descriptor.
  absl::flat_hash_map<int, ReverseTunnelLifecycleInfo> fd_to_lifecycle_info_;

  // Map of node ID to cluster, for all nodes that have a reverse tunnel socket.
  absl::flat_hash_map<std::string, std::string> node_to_cluster_map_;

  // Cluster information for tracking member nodes.
  struct ClusterInfo {
    // List of node IDs that belong to this cluster and have any sockets (idle or used).
    std::vector<std::string> nodes;
    // Round-robin index for load distribution when selecting member nodes.
    size_t round_robin_index = 0;
  };

  // Map of cluster IDs to cluster node information.
  // A cluster entry is added when a reverse tunnel is accepted from a node in that cluster
  // and is removed only when all nodes in the cluster have no remaining sockets.
  absl::flat_hash_map<std::string, ClusterInfo> cluster_to_node_info_map_;

  // File events and timers for ping functionality.
  absl::flat_hash_map<int, Event::FileEventPtr> fd_to_event_map_;
  absl::flat_hash_map<int, Event::TimerPtr> fd_to_timer_map_;

  // Per-connection send timers that schedule individual ping sends with jitter.
  absl::flat_hash_map<int, Event::TimerPtr> fd_to_ping_send_timer_map_;

  // Per connection start time for tracking latency histogram metrics.
  // The time is calculated from after the handshake complete -> reverse_tunnel_filter transfers
  // this to us.
  absl::flat_hash_map<int, MonotonicTime> fd_to_start_time_map_;

  // Consecutive ping misses per file descriptor. A read that is not RPING leaves an outstanding
  // ping's response timer armed, so its timeout can add a second miss. Any such read in the run
  // names the close reason.
  struct PingMisses {
    uint32_t count{0};
    bool unexpected_data{false};
  };
  absl::flat_hash_map<int, PingMisses> fd_to_ping_misses_;
  // RPING messages written and not yet echoed per file descriptor: one more for each RPING sent,
  // one fewer, never below zero, for each RPING read. A tunnel onboards only at an answered echo
  // that leaves none in flight, so no echo of an earlier RPING can still arrive on the pooled
  // connection.
  absl::flat_hash_map<int, uint32_t> fd_to_unanswered_rpings_;
  // Miss threshold before declaring a socket dead.
  static constexpr uint32_t kDefaultMissThreshold = 3;
  uint32_t miss_threshold_{kDefaultMissThreshold};

  std::chrono::seconds ping_interval_{0};

  // Per node counter for total active FDs.
  absl::flat_hash_map<std::string, uint32_t> node_to_active_fd_count_;

  // Draining sockets remain live for existing streams but cannot receive new streams.
  absl::flat_hash_set<int> draining_fds_;
  absl::flat_hash_map<std::string, uint32_t> node_to_selectable_fd_count_;

  // Upstream extension for stats integration.
  ReverseTunnelAcceptorExtension* extension_;

  // Map of node IDs to the number of idle sockets this worker holds for the node in
  // accepted_reverse_connections_, plus its onboarded sockets and sockets already picked for it and
  // in flight to its dispatcher. Requests only take idle sockets from their own worker, so new
  // sockets go to the worker with the fewest. Guarded by socket_manager_lock since other workers
  // read and write it.
  absl::flat_hash_map<std::string, int> node_to_conn_count_map_;

  bool tenant_isolation_enabled_{false};
  uint32_t max_connections_per_node_{0};

  // Global list of all socket managers across threads for rebalancing.
  static std::vector<UpstreamSocketManager*> socket_managers_;
  static absl::Mutex socket_manager_lock;
};

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
