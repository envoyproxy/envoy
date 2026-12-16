#pragma once

#include <string>

#include "envoy/common/pure.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

/**
 * The outcome of handing a parked reverse tunnel to onboarding. NotEnabled is first, so a
 * value-initialized result reads as a refusal. Every result but Onboarded leaves the tunnel parked,
 * except ConnectFailed after the connect took the tunnel, which then belongs to the connection that
 * took it.
 * Neither the socket manager nor the cluster counts a result in a stat, so the caller that starts
 * onboarding must count each one.
 */
enum class TunnelOnboardingResult {
  // The cluster did not opt in to onboarding.
  NotEnabled,
  // The socket is not parked on this worker, it is draining, a ping it was sent is unanswered, part
  // of a response is read or a miss is recorded, the call comes from inside the socket's own ping
  // read before it is done,
  // another onboarding call is running on this worker, or the worker has no socket manager or no
  // onboarding slot armed for the call.
  NotParked,
  // The cluster's or the node's host's connection circuit breaker is at its limit.
  Overflow,
  // Onboarding counts max_connections hosts and none for the tunnel's node.
  HostLimit,
  // This worker's priority set does not hold the node's host, as for a new node until the main
  // thread adds its host, so a cluster update would not drain its pool. A later call onboards the
  // tunnel once the worker holds the host.
  HostPending,
  // The cluster has no pool for the host on this worker, a runtime override set a pool limit, the
  // cluster was replaced, or the pool refused as draining or not HTTP/2.
  PoolUnavailable,
  // The overload manager's connection pool load shed point refused the connection.
  LoadShed,
  // The pool's connection did not take the tunnel, the pool could not create the connection, or
  // the connection took the tunnel and the pool then reported a refusal. A connection that did not
  // take the tunnel fails its connect, which the host's and the cluster's connect failure stats
  // count.
  ConnectFailed,
  // The tunnel is a connection in its node's default-priority HTTP/2 pool.
  Onboarded,
};
static_assert(TunnelOnboardingResult{} == TunnelOnboardingResult::NotEnabled,
              "a value-initialized TunnelOnboardingResult must be a refusal");

/**
 * Turns a parked reverse tunnel into an idle HTTP/2 connection in a reverse connection cluster's
 * pool. A reverse connection cluster's per-worker load balancer implements it, so a caller on a
 * worker reaches it through that worker's thread local cluster. The caller is the worker's
 * UpstreamSocketManager::onboardSocket(), which arms the slot the pool's connect takes the tunnel
 * from.
 */
class TunnelOnboarding {
public:
  virtual ~TunnelOnboarding() = default;

  /**
   * Opens one idle connection in the default-priority pool of node_id's host on the calling
   * worker. A new node's host is created if the cluster's bounds allow it, and the call refuses
   * with HostPending until the calling worker holds that host. Called only on a worker, from
   * inside UpstreamSocketManager::onboardSocket(), whose armed slot holds the socket the
   * connection takes; a call without one is refused.
   * @param node_id the node the tunnel registered, tenant-scoped under tenant isolation.
   * @return Onboarded if the pool opened the connection, or why it did not.
   */
  virtual TunnelOnboardingResult onboardTunnel(const std::string& node_id) PURE;
};

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
