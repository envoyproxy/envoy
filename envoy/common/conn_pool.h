#pragma once

#include <functional>

#include "envoy/common/pure.h"
#include "envoy/event/deferred_deletable.h"
#include "envoy/upstream/upstream.h"

namespace Envoy {
namespace ConnectionPool {

/**
 * Controls the behavior of a canceled stream.
 */
enum class CancelPolicy {
  // By default, canceled streams allow a pending connection to complete and become
  // available for a future stream.
  Default,
  // When a stream is canceled, closes a pending connection if there will still be sufficient
  // connections to serve pending streams. CloseExcess is largely useful for callers that never
  // re-use connections (e.g. by closing rather than releasing connections). Using CloseExcess in
  // this situation guarantees that no idle connections will be held open by the conn pool awaiting
  // a connection stream.
  CloseExcess,
};

/**
 * Handle that allows a pending connection or stream to be canceled before it is completed.
 */
class Cancellable {
public:
  virtual ~Cancellable() = default;

  /**
   * Cancel the pending connection or stream.
   * @param cancel_policy a CancelPolicy that controls the behavior of this cancellation.
   */
  virtual void cancel(CancelPolicy cancel_policy) PURE;
};

/**
 * Controls the behavior when draining a connection pool.
 */
enum class DrainBehavior {
  // Starts draining a pool, by gracefully completing all requests and gracefully closing all
  // connections, in preparation for deletion. It is invalid to create new streams or
  // connections from this pool after draining a pool with this behavior.
  DrainAndDelete,
  // Actively drain all existing connection pool connections. This can be used in cases where
  // the connection pool is not being destroyed, but the caller wishes to make sure that
  // all new streams take place on a new connection. For example, when a health check failure
  // occurs.
  DrainExistingConnections,
  // Same as DrainExistingConnections, but only drains connections unable to migrate to a different
  // network on mobile.
  DrainExistingNonMigratableConnections,
};

class Instance;
using DrainConnectionsPoolPredicate = std::function<bool(Instance&)>;

/**
 * An instance of a generic connection pool.
 */
class Instance {
public:
  virtual ~Instance() = default;

  /**
   * Called when a connection pool has no pending streams, busy connections, or ready connections.
   */
  using IdleCb = std::function<void()>;

  /**
   * Register a callback that gets called when the connection pool is fully idle.
   */
  virtual void addIdleCallback(IdleCb cb) PURE;

  /**
   * Returns true if the pool does not have any connections or pending requests.
   */
  virtual bool isIdle() const PURE;

  /**
   * Drains the connections in a pool.
   * @param drain_behavior A DrainBehavior that controls the behavior of the draining.
   */
  virtual void drainConnections(DrainBehavior drain_behavior) PURE;

  /**
   * @return Upstream::HostDescriptionConstSharedPtr the host for which connections are pooled.
   */
  virtual Upstream::HostDescriptionConstSharedPtr host() const PURE;

  /**
   * @return const Network::ConnectionSocket::OptionsSharedPtr& the socket
   * options used to configure connections in this pool.
   */
  virtual const Network::ConnectionSocket::OptionsSharedPtr& socketOptions() PURE;

  /**
   * Creates an upstream connection, if existing connections do not meet both current and
   * anticipated load.
   *
   * @return true if a connection was preconnected, false otherwise.
   */
  virtual bool maybePreconnect(float preconnect_ratio) PURE;
};

enum class PoolFailureReason {
  // A resource overflowed and policy prevented a new connection from being created.
  Overflow,
  // A local connection failure took place while creating a new connection.
  LocalConnectionFailure,
  // A remote connection failure took place while creating a new connection.
  RemoteConnectionFailure,
  // A timeout occurred while creating a new connection.
  Timeout,
  // The stream waited in the pool's pending queue longer than the cluster's pending request
  // timeout. This says the pool lacked capacity, not that the host failed.
  PendingTimeout,
};

/**
 * The outcome of a request to open one idle connection in a pool. NotSupported is first, so a
 * value-initialized result reads as a refusal.
 */
enum class OpenIdleConnectionResult {
  // The pool does not open idle connections on request.
  NotSupported,
  // The pool created a new connection, which is connecting when the call returns.
  Opened,
  // The pool is draining for deletion or is queued for deferred deletion.
  Draining,
  // The per-host or the cluster connection circuit breaker is at its limit.
  Overflow,
  // The overload manager's connection pool load shed point refused the connection.
  LoadShed,
  // The pool could not create the connection.
  ConnectionFailure,
};
static_assert(OpenIdleConnectionResult{} == OpenIdleConnectionResult::NotSupported,
              "a value-initialized OpenIdleConnectionResult must be a refusal");

} // namespace ConnectionPool
} // namespace Envoy
