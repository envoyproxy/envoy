#pragma once

#include <functional>
#include <memory>

#include "envoy/common/conn_pool.h"
#include "envoy/common/pure.h"
#include "envoy/event/deferred_deletable.h"
#include "envoy/http/codec.h"
#include "envoy/upstream/upstream.h"

namespace Envoy {
namespace Http {
namespace ConnectionPool {

using PoolFailureReason = ::Envoy::ConnectionPool::PoolFailureReason;
using OpenIdleConnectionResult = ::Envoy::ConnectionPool::OpenIdleConnectionResult;
using Cancellable = ::Envoy::ConnectionPool::Cancellable;

/**
 * Pool callbacks invoked in the context of a newStream() call, either synchronously or
 * asynchronously.
 */
class Callbacks {
public:
  virtual ~Callbacks() = default;

  /**
   * Called when a pool error occurred and no connection could be acquired for making the request.
   * @param reason supplies the failure reason.
   * @param transport_failure_reason supplies the details of the transport failure reason.
   * @param host supplies the description of the host that caused the failure. This may be nullptr
   *             if no host was involved in the failure (for example overflow). For a pending
   *             timeout it is the pool's host, which a caller does not charge for the timeout.
   */
  virtual void onPoolFailure(PoolFailureReason reason, absl::string_view transport_failure_reason,
                             Upstream::HostDescriptionConstSharedPtr host) PURE;

  /**
   * Called when a connection is available to process a request/response.
   * @param encoder supplies the request encoder to use.
   * @param host supplies the description of the host that will carry the request. For logical
   *             connection pools the description may be different each time this is called.
   * @param info supplies the stream info object associated with the upstream L4 connection.
   * @param protocol supplies the protocol associated with the stream, or std::nullopt for raw TCP.
   */
  virtual void onPoolReady(RequestEncoder& encoder, Upstream::HostDescriptionConstSharedPtr host,
                           StreamInfo::StreamInfo& info,
                           std::optional<Http::Protocol> protocol) PURE;
};

class Instance;

/**
 * Pool callbacks invoked to track the lifetime of connections in the pool.
 */
class ConnectionLifetimeCallbacks {
public:
  virtual ~ConnectionLifetimeCallbacks() = default;

  /**
   * Called when a connection is open for requests in a pool.
   * @param pool which the connection is associated with.
   * @param hash_key the hash key used for this connection.
   * @param connection newly open connection.
   */
  virtual void onConnectionOpen(Instance& pool, std::vector<uint8_t>& hash_key,
                                const Network::Connection& connection) PURE;

  /**
   * Called when a connection is draining and may no longer be used for requests.
   * @param pool which the connection is associated with.
   * @param hash_key the hash key used for this connection.
   * @param connection newly open connection.
   */
  virtual void onConnectionDraining(Instance& pool, std::vector<uint8_t>& hash_key,
                                    const Network::Connection& connection) PURE;
};

/**
 * An instance of a generic connection pool.
 */
class Instance : public Envoy::ConnectionPool::Instance, public Event::DeferredDeletable {
public:
  struct StreamOptions {
    // True if the request can be sent as early data.
    bool can_send_early_data_;
    // True if the request can be sent over HTTP/3.
    bool can_use_http3_;
  };

  ~Instance() override = default;

  /**
   * Determines whether the connection pool is actively processing any requests.
   * @return true if the connection pool has any pending requests or any active requests.
   */
  virtual bool hasActiveConnections() const PURE;

  /**
   * Create a new stream on the pool.
   * @param response_decoder supplies the decoder events to fire when the response is
   *                         available.
   * @param cb supplies the callbacks to invoke when the connection is ready or has failed. The
   *           callbacks may be invoked immediately within the context of this call if there is a
   *           ready connection or an immediate failure. In this case, the routine returns nullptr.
   * @param options specifies how to create the requested stream.
   * @return Cancellable* If no connection is ready, the callback is not invoked, and a handle
   *                      is returned that can be used to cancel the request. Otherwise, one of the
   *                      callbacks is called and the routine returns nullptr. NOTE: Once a callback
   *                      is called, the handle is no longer valid and any further cancellation
   *                      should be done by resetting the stream.
   * @warning Do not call cancel() from the callbacks, as the request is implicitly canceled when
   *          the callbacks are called.
   */
  virtual Cancellable* newStream(Http::ResponseDecoder& response_decoder, Callbacks& callbacks,
                                 const StreamOptions& options) PURE;

  /**
   * Opens exactly one new connection, whatever the pool's current or anticipated load. Unlike
   * maybePreconnect(), the connection is created even when existing connections have capacity, and
   * it is created before this call returns. The pool holds it like any other connection, so it is
   * idle once connected unless streams are pending, which it then serves.
   *
   * The pool does not promise to keep the connection. A connect failure purges the pool's pending
   * streams as any connect failure does, and the cluster's idle_timeout closes the idle connection.
   * A pool with no pending or active streams can be evicted at the cluster's max_connection_pools
   * limit whatever idle connections it holds, and eviction destroys it at once, within the call
   * that fetches another pool. A pool whose last connection closes is erased and deferred-deleted,
   * while a refused call leaves a freshly fetched pool in place. So a caller fetches the pool
   * immediately before each call and keeps neither the pool nor the HttpPoolData that wraps it past
   * the call.
   *
   * The per-host and cluster connection circuit breakers apply even when the pool has no
   * connection, and then the pool's new connection load shed point. The breakers are a backstop,
   * not a reservation. Their limits are shared by every worker and by all other traffic to the
   * cluster, the check reserves nothing, so concurrent workers can briefly exceed them, and a
   * cluster's max_connections defaults to 1024 while the per-host limit defaults to unbounded. So
   * the caller bounds how often it calls.
   *
   * Host health and the cluster's preconnect_enabled_metadata matcher are not read, since they gate
   * only anticipatory connections, and the caller names the host and asks for this connection. A
   * host that fails health checking has its HTTP pools drained with DrainExistingConnections, not
   * DrainAndDelete, so this method still opens a connection to it. A caller that must avoid
   * unhealthy hosts checks the host's health itself.
   *
   * A refusal counts no upstream_cx_overflow and no other pool, host or cluster stat, so the caller
   * counts it. A LoadShed refusal is counted only by the load shed point's own shed_load_count.
   *
   * Only a pool that serves HTTP/2 alone opens a connection. Every other pool returns
   * NotSupported.
   *
   * @return OpenIdleConnectionResult Opened if the connection was created, or why it was not.
   */
  virtual OpenIdleConnectionResult openIdleConnection() {
    return OpenIdleConnectionResult::NotSupported;
  }

  /**
   * Returns a user-friendly protocol description for logging.
   * @return absl::string_view a protocol description for logging.
   */
  virtual absl::string_view protocolDescription() const PURE;
};

using InstancePtr = std::unique_ptr<Instance>;

} // namespace ConnectionPool
} // namespace Http
} // namespace Envoy
