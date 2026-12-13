#pragma once

#include "envoy/common/conn_pool.h"
#include "envoy/event/dispatcher.h"
#include "envoy/network/connection.h"
#include "envoy/server/overload/overload_manager.h"
#include "envoy/stats/timespan.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/debug_recursion_checker.h"
#include "source/common/common/dump_state_utils.h"
#include "source/common/common/linked_object.h"
#include "source/common/conn_pool/pending_stream.h"
#include "source/common/queue_policy/queue_policy_base.h"

#include "absl/strings/string_view.h"
#include "fmt/ostream.h"

namespace Envoy {
namespace ConnectionPool {

using PendingStreamQueuePtr = Envoy::Extensions::QueuePolicy::QueuePolicyUniquePtr<PendingStream>;

class ConnPoolImplBase;

// A placeholder struct for whatever data a given connection pool needs to
// successfully attach an upstream connection to a downstream connection.
struct AttachContext {
  // Add a virtual destructor to allow for the dynamic_cast ASSERT in typedContext.
  virtual ~AttachContext() = default;
};

// ActiveClient provides a base class for connection pool clients that handles connection timings
// as well as managing the connection timeout.
class ActiveClient : public LinkedObject<ActiveClient>,
                     public Network::ConnectionCallbacks,
                     public Event::DeferredDeletable,
                     protected Logger::Loggable<Logger::Id::pool> {
public:
  ActiveClient(ConnPoolImplBase& parent, uint32_t lifetime_stream_limit,
               uint32_t effective_concurrent_streams, uint32_t concurrent_stream_limit);
  ActiveClient(ConnPoolImplBase& parent, uint32_t lifetime_stream_limit,
               uint32_t concurrent_stream_limit);
  ~ActiveClient() override;

  virtual void releaseResources() { releaseResourcesBase(); }
  void releaseResourcesBase();

  // Network::ConnectionCallbacks
  void onAboveWriteBufferHighWatermark() override {}
  void onBelowWriteBufferLowWatermark() override {}

  // Called if the connection does not complete within the cluster's connectTimeout()
  void onConnectTimeout();

  // Called if the maximum connection duration is reached.
  void onConnectionDurationTimeout();

  // Returns the concurrent stream limit, accounting for if the total stream limit
  // is less than the concurrent stream limit.
  virtual uint32_t effectiveConcurrentStreamLimit() const {
    return std::min(remaining_streams_, concurrent_stream_limit_);
  }

  // Returns the application protocol, or std::nullopt for TCP.
  virtual std::optional<Http::Protocol> protocol() const PURE;

  virtual uint32_t currentUnusedCapacity() const {
    if (concurrent_stream_limit_ <= numActiveStreams()) {
      return 0;
    }
    return std::min(remaining_streams_, concurrent_stream_limit_ - numActiveStreams());
  }

  // Initialize upstream read filters. Called when connected.
  virtual void initializeReadFilters() PURE;

  // Closes the underlying connection.
  virtual void
  close(Envoy::Network::ConnectionCloseType type = Envoy::Network::ConnectionCloseType::NoFlush,
        absl::string_view details = "") PURE;
  // Returns the ID of the underlying connection.
  virtual uint64_t id() const PURE;
  // Returns true if this closed with an incomplete stream, for stats tracking/ purposes.
  virtual bool closingWithIncompleteStream() const PURE;
  // Returns the number of active streams on this connection.
  virtual uint32_t numActiveStreams() const PURE;

  // Return true if it is ready to dispatch the next stream.
  virtual bool readyForStream() const {
    ASSERT(!supportsEarlyData());
    return state_ == State::Ready;
  }

  enum class State {
    Connecting,        // Connection is not yet established.
    ReadyForEarlyData, // Any additional early data stream can be immediately dispatched to this
                       // connection.
    Ready,             // Additional streams may be immediately dispatched to this connection.
    Busy,              // Connection is at its concurrent stream limit.
    Draining,          // No more streams can be dispatched to this connection, and it will be
                       // closed when all streams complete.
    Closed             // Connection is closed and object is queued for destruction.
  };

  State state() const { return state_; }

  void setState(State state) {
    if (state == State::ReadyForEarlyData && !supportsEarlyData()) {
      IS_ENVOY_BUG("Unable to set state to ReadyForEarlyData in a client which does not support "
                   "early data.");
      return;
    }
    // If the client is transitioning to draining, update the remaining
    // streams and pool and cluster capacity.
    if (state == State::Draining) {
      drain();
    }
    state_ = state;
  }

  // Sets the remaining streams to 0, and updates pool and cluster capacity.
  virtual void drain();

  virtual bool hasHandshakeCompleted() const {
    ASSERT(!supportsEarlyData());
    return state_ != State::Connecting;
  }

  ConnPoolImplBase& parent_;
  // The count of remaining streams allowed for this connection.
  // This will start out as the total number of streams per connection if capped
  // by configuration, or it will be set to std::numeric_limits<uint32_t>::max() to be
  // (functionally) unlimited.
  // TODO: this could be moved to an optional to make it actually unlimited.
  uint32_t remaining_streams_;
  // The will start out as the upper limit of max concurrent streams for this connection
  // if capped by configuration, or it will be set to std::numeric_limits<uint32_t>::max()
  // to be (functionally) unlimited.
  uint32_t configured_stream_limit_;
  // The max concurrent stream for this connection, it's initialized by `configured_stream_limit_`
  // and can be adjusted by SETTINGS frame, but the max value of it can't exceed
  // `configured_stream_limit_`.
  uint32_t concurrent_stream_limit_;
  // When a SETTINGS frame reduces concurrent_stream_limit_ below the active stream count,
  // the raw capacity would be negative. This debt tracks that negative portion which is NOT
  // reflected in the pool-level connecting_and_connected_stream_capacity_, preventing that
  // aggregate from going negative and confusing preconnect logic.
  uint32_t capacity_debt_{0};
  Upstream::HostDescriptionConstSharedPtr real_host_description_;
  Stats::TimespanPtr conn_connect_ms_;
  Stats::TimespanPtr conn_length_;
  Event::TimerPtr connect_timer_;
  Event::TimerPtr connection_duration_timer_;
  bool resources_released_{false};
  bool timed_out_{false};
  // TODO(danzh) remove this once http codec exposes the handshake state for h3.
  bool has_handshake_completed_{false};

protected:
  // HTTP/3 subclass should override this.
  virtual bool supportsEarlyData() const { return false; }

private:
  State state_{State::Connecting};
};

using ActiveClientPtr = std::unique_ptr<ActiveClient>;

// Base class that handles stream queueing logic shared between connection pool implementations.
class ConnPoolImplBase : protected Logger::Loggable<Logger::Id::pool> {
public:
  ConnPoolImplBase(Upstream::HostConstSharedPtr host, Upstream::ResourcePriority priority,
                   Event::Dispatcher& dispatcher,
                   const Network::ConnectionSocket::OptionsSharedPtr& options,
                   const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
                   Upstream::ClusterConnectivityState& state,
                   Server::OverloadManager& overload_manager);
  virtual ~ConnPoolImplBase();

  void deleteIsPendingImpl();
  // By default, the connection pool will track connected and connecting stream
  // capacity as streams are created and destroyed. QUIC does custom stream
  // accounting so will override this to false.
  virtual bool trackStreamCapacity() { return true; }

  // A helper function to get the specific context type from the base class context.
  template <class T> T& typedContext(AttachContext& context) {
    ASSERT(dynamic_cast<T*>(&context) != nullptr);
    return *static_cast<T*>(&context);
  }

  // Determines if prefetching is warranted based on the number of streams in
  // use, pending streams, anticipated and/or currently unused capacity, and
  // preconnect configuration.
  //
  // If anticipate_incoming_stream is true this assumes a call to newStream is
  // pending, which is true for global preconnect.
  static bool shouldConnect(size_t pending_streams, size_t active_streams,
                            uint64_t connecting_and_connected_capacity, float preconnect_ratio,
                            bool anticipate_incoming_stream = false);

  // Envoy::ConnectionPool::Instance implementation helpers
  void addIdleCallbackImpl(Instance::IdleCb cb);
  // Returns true if the pool is idle.
  bool isIdleImpl() const;
  void drainConnectionsImpl(DrainBehavior drain_behavior);
  const Upstream::HostConstSharedPtr& host() const { return host_; }
  // Called if this pool is likely to be picked soon, to determine if it's worth preconnecting.
  bool maybePreconnectImpl(float global_preconnect_ratio);
  // Creates exactly one connection whatever the demand, for a caller that wants it idle in the
  // pool. See Http::ConnectionPool::Instance::openIdleConnection().
  OpenIdleConnectionResult openIdleConnectionImpl();

  // Closes and destroys all connections. This must be called in the destructor of
  // derived classes because the derived ActiveClient will downcast parent_ to a more
  // specific type of ConnPoolImplBase, but if the more specific part is already destructed
  // (due to bottom-up destructor ordering in c++) that access will be invalid.
  void destructAllConnections();

  // Returns a new instance of ActiveClient.
  virtual ActiveClientPtr instantiateActiveClient() PURE;

  // Gets a pointer to the list that currently owns this client.
  std::list<ActiveClientPtr>& owningList(ActiveClient::State state);

  // Removes the PendingStream from the list of streams. Called when the PendingStream is
  // cancelled, e.g. when the stream is reset before a connection has been established.
  void onPendingStreamCancel(PendingStream& stream, Envoy::ConnectionPool::CancelPolicy policy);
  // Called as a stream whose timeout passed while a connection was being established is destroyed.
  void onPendingStreamPastDeadlineDestroyed() {
    ASSERT(pending_streams_past_deadline_ > 0);
    --pending_streams_past_deadline_;
  }

  // Fails all pending streams, calling onPoolFailure on the associated callbacks.
  void purgePendingStreams(const Upstream::HostDescriptionConstSharedPtr& host_description,
                           absl::string_view failure_reason,
                           ConnectionPool::PoolFailureReason pool_failure_reason);

  // Closes any idle connections as this pool is drained.
  void closeIdleConnectionsForDrainingPool();

  // Changes the state_ of an ActiveClient and moves to the appropriate list.
  void transitionActiveClientState(ActiveClient& client, ActiveClient::State new_state);

  void onConnectionEvent(ActiveClient& client, absl::string_view failure_reason,
                         Network::ConnectionEvent event);

  // Check if the pool has gone idle and invoke idle notification callbacks.
  void checkForIdleAndNotify();

  // See if the pool has gone idle. If we're draining, this will also close idle connections.
  void checkForIdleAndCloseIdleConnsIfDraining();

  void scheduleOnUpstreamReady();
  ConnectionPool::Cancellable* newStreamImpl(AttachContext& context, bool can_send_early_data);

  virtual ConnectionPool::Cancellable* newPendingStream(AttachContext& context,
                                                        bool can_send_early_data) PURE;

  virtual void attachStreamToClient(Envoy::ConnectionPool::ActiveClient& client,
                                    AttachContext& context);

  virtual void onPoolFailure(const Upstream::HostDescriptionConstSharedPtr& host_description,
                             absl::string_view failure_reason,
                             ConnectionPool::PoolFailureReason pool_failure_reason,
                             AttachContext& context) PURE;
  virtual void onPoolReady(ActiveClient& client, AttachContext& context) PURE;
  // Called by derived classes any time a stream is completed or destroyed for any reason.
  void onStreamClosed(Envoy::ConnectionPool::ActiveClient& client, bool delay_attaching_stream);

  Event::Dispatcher& dispatcher() { return dispatcher_; }
  Upstream::ResourcePriority priority() const { return priority_; }
  const Network::ConnectionSocket::OptionsSharedPtr& socketOptions() { return socket_options_; }
  const Network::TransportSocketOptionsConstSharedPtr& transportSocketOptions() {
    return transport_socket_options_;
  }
  bool hasPendingStreams() const { return pendingStreamCount() != 0; }

  void decrClusterStreamCapacity(uint32_t delta) {
    ASSERT(connecting_and_connected_stream_capacity_ >= delta);
    cluster_connectivity_state_.decrConnectingAndConnectedStreamCapacity(delta);
    connecting_and_connected_stream_capacity_ -= delta;
  }
  void incrClusterStreamCapacity(uint32_t delta) {
    cluster_connectivity_state_.incrConnectingAndConnectedStreamCapacity(delta);
    connecting_and_connected_stream_capacity_ += delta;
  }
  void dumpState(std::ostream& os, int indent_level = 0) const {
    const char* spaces = spacesForLevel(indent_level);
    os << spaces << "ConnPoolImplBase " << this << DUMP_MEMBER(ready_clients_.size())
       << DUMP_MEMBER(busy_clients_.size()) << DUMP_MEMBER(connecting_clients_.size())
       << DUMP_MEMBER(connecting_stream_capacity_)
       << DUMP_MEMBER(connecting_and_connected_stream_capacity_) << DUMP_MEMBER(num_active_streams_)
       << DUMP_MEMBER(pending_streams_.size())
       << " per upstream preconnect ratio: " << perUpstreamPreconnectRatio();
  }

  friend std::ostream& operator<<(std::ostream& os, const ConnPoolImplBase& s) {
    s.dumpState(os);
    return os;
  }

  // Helper for use as the 2nd argument to ASSERT.
  std::string dumpState() const;

  void decrConnectingAndConnectedStreamCapacity(uint32_t delta, ActiveClient& client);
  void incrConnectingAndConnectedStreamCapacity(uint32_t delta, ActiveClient& client);

  // Called when an upstream is ready to serve pending streams.
  void onUpstreamReady();

  // Called when an upstream is ready to serve early data streams.
  void onUpstreamReadyForEarlyData(ActiveClient& client);

protected:
  virtual void onConnected(Envoy::ConnectionPool::ActiveClient&) {}
  virtual void onConnectFailed(Envoy::ConnectionPool::ActiveClient&) {}

  enum class ConnectionResult {
    FailedToCreateConnection,
    CreatedNewConnection,
    ShouldNotConnect,
    NoConnectionRateLimited,
    CreatedButRateLimited,
    LoadShed,
  };
  // Creates up to 3 connections, based on the preconnect ratio.
  // Returns the ConnectionResult of the last attempt.
  ConnectionResult tryCreateNewConnections();

  // Creates a new connection if there is sufficient demand, it is allowed by resourceManager, or
  // to avoid starving this pool.
  // Demand is determined either by perUpstreamPreconnectRatio() or global_preconnect_ratio
  // if this is called by maybePreconnect()
  ConnectionResult tryCreateNewConnection(float global_preconnect_ratio = 0);

  // A helper function which determines if a canceled pending connection should
  // be closed as excess or not.
  bool connectingConnectionIsExcess(const ActiveClient& client) const;

  // A helper function which determines if a new incoming stream should trigger
  // connection preconnect.
  bool shouldCreateNewConnection(float global_preconnect_ratio) const;

  float perUpstreamPreconnectRatio() const;

  ConnectionPool::Cancellable*
  addPendingStream(Envoy::ConnectionPool::PendingStreamPtr&& pending_stream) {
    PendingStream& stream = *pending_stream;
    if (pending_rq_timeout_.has_value()) {
      // The stream owns its timer, and every path that takes it out of the queue destroys it.
      stream.timeout_timer_ =
          dispatcher_.createTimer([this, &stream]() { onPendingStreamTimeout(stream); });
      stream.timeout_timer_->enableTimer(*pending_rq_timeout_);
    }
    LinkedList::moveIntoListBack(std::move(pending_stream), pending_streams_);
    pending_stream_queue_->add(stream, {dispatcher_.timeSource().monotonicTime()});
    ASSERT(pending_stream_queue_->size() == pending_streams_.size());
    cluster_connectivity_state_.incrPendingStreams(1);
    updateQueueOverloadedGauge();
    return &stream;
  }

  bool hasActiveStreams() const { return num_active_streams_ > 0; }

  // Set by a pool whose onConnected() replaces the client that connected with another one that
  // connects next, so the streams past their deadline wait for that one.
  bool connected_client_replaced_{false};

  const Upstream::HostConstSharedPtr host_;
  const Upstream::ResourcePriority priority_;

  Event::Dispatcher& dispatcher_;
  const Network::ConnectionSocket::OptionsSharedPtr socket_options_;
  const Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;

  // True if the max requests circuit breakers apply.
  // This will be false for the TCP pool, true otherwise.
  virtual bool enforceMaxRequests() const { return true; }

  std::list<Instance::IdleCb> idle_callbacks_;

  // When calling purgePendingStreams, this list will be used to hold the streams we are about
  // to purge. We need this if one cancelled streams cancels a different pending stream
  std::list<PendingStreamPtr> pending_streams_to_purge_;

  // Clients that are ready to handle additional streams.
  // All entries are in state Ready.
  std::list<ActiveClientPtr> ready_clients_;

  // Clients that are not ready to handle additional streams due to being Busy or Draining.
  std::list<ActiveClientPtr> busy_clients_;

  // Clients that are not ready to handle additional streams because they are Connecting.
  std::list<ActiveClientPtr> connecting_clients_;

  // Clients that are ready to handle additional early data streams because they have 0-RTT
  // credentials.
  std::list<ActiveClientPtr> early_data_clients_;

  // The number of streams that can be immediately dispatched
  // if all Connecting connections become connected.
  uint32_t connecting_stream_capacity_{0};

private:
  // Drain all the clients in the given list.
  // Prerequisite: the given clients shouldn't be idle.
  void drainClients(std::list<ActiveClientPtr>& clients);

  // Fails a stream that waited in the pending queue for the cluster's pending request timeout,
  // unless no connection that can take a stream is established and one is still being established.
  void onPendingStreamTimeout(PendingStream& stream);
  // Fails each queued stream whose timeout passed while the pool established a connection.
  void failPendingStreamsPastDeadline();
  void failPendingStreamPastDeadline(PendingStream& stream);
  // Whether a connection to the host that is not draining has completed its handshake.
  bool hasEstablishedConnection() const;
  // Whether a connection to the host that is not draining is still completing its handshake.
  bool isEstablishingConnection() const;

  void assertCapacityCountsAreCorrect();
  // Instantiates a client and adds it and its stream capacity to the pool. Returns false if the
  // client could not be created.
  bool createNewClient();
  void updateQueueOverloadedGauge();
  void clearQueueOverloadedGauge();
  size_t pendingStreamCount() const;
  PendingStreamPtr popPendingStream();
  PendingStreamPtr removePendingStream(PendingStream& stream);

  Upstream::ClusterConnectivityState& cluster_connectivity_state_;

  // Owns every stream represented in pending_stream_queue_.
  std::list<PendingStreamPtr> pending_streams_;
  // Non-owning policy that determines the order in which pending streams are dispatched.
  PendingStreamQueuePtr pending_stream_queue_;
  // The cluster's bound on how long a stream may wait in the pending queue, if any.
  const std::optional<std::chrono::milliseconds> pending_rq_timeout_;
  // The number of live streams whose timeout passed while a connection was being established.
  uint32_t pending_streams_past_deadline_{0};
  bool queue_overloaded_{false};

  // The number of streams that can be immediately dispatched from the current
  // `ready_clients_` plus `connecting_stream_capacity_`.
  uint64_t connecting_and_connected_stream_capacity_{0};

  // The number of streams currently attached to clients.
  uint32_t num_active_streams_{0};

  // Whether the connection pool is currently in the process of closing
  // all connections so that it can be gracefully deleted.
  bool is_draining_for_deletion_{false};

  // True iff this object is in the deferred delete list.
  bool deferred_deleting_{false};

  Event::SchedulableCallbackPtr upstream_ready_cb_;
  Common::DebugRecursionChecker recursion_checker_;
  Server::LoadShedPoint* create_new_connection_load_shed_{nullptr};

protected:
  bool skip_pending_overflow_on_active_rq_;
};

} // namespace ConnectionPool
} // namespace Envoy

// NOLINT(namespace-envoy)
namespace fmt {
template <> struct formatter<Envoy::ConnectionPool::ConnPoolImplBase> : ostream_formatter {};
} // namespace fmt
