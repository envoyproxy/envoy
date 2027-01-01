#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "envoy/common/random_generator.h"
#include "envoy/network/address.h"
#include "envoy/network/connection.h"
#include "envoy/network/connection_balancer.h"
#include "envoy/network/filter.h"
#include "envoy/network/listen_socket.h"
#include "envoy/network/listener.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/overload/thread_local_overload_state.h"

#include "source/common/common/interval_value.h"

#include "absl/container/flat_hash_set.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Network {

// This interface allows for a listener to perform an alternative behavior when a
// packet can't be routed correctly during draining; for example QUIC packets that
// are not for an existing connection.
// This is currently supported for QUIC listeners to forward packets to the child instance.
// TODO(mattklein123): determine if other UDP listeners have a reason to do this.
class NonDispatchedUdpPacketHandler {
public:
  virtual ~NonDispatchedUdpPacketHandler() = default;

  /**
   * @param worker_index the worker the packet was received on.
   * @param listener_address the address the receiving listener is bound to, including its network
   *        namespace if any. This may differ from the packet's local address, e.g. on transparent
   *        sockets, and identifies the listener the packet belongs to.
   * @param packet the received packet.
   */
  virtual void handle(uint32_t worker_index, const Network::Address::Instance& listener_address,
                      const Network::UdpRecvData& packet) PURE;
};

// Additional options for ConnectionHandler::ActiveListener::shutdownListener.
// As a struct so that in the event of future additional parameters, the change
// is isolated rather than cascading through all layers, mocks, etc.
struct ExtraShutdownListenerOptions {
  OptRef<NonDispatchedUdpPacketHandler> non_dispatched_udp_packet_handler_;
  // Hot restart parent only: report whether this UDP listener has drained.
  bool check_hot_restart_drain_{false};
  // Hot restart parent only: stop reading the UDP socket once the child reads it.
  bool stop_udp_reading_{false};
};

/**
 * Abstract connection handler.
 */
class ConnectionHandler {
public:
  virtual ~ConnectionHandler() = default;

  /**
   * @return uint64_t the number of active connections owned by the handler.
   */
  virtual uint64_t numConnections() const PURE;

  /**
   * Increment the return value of numConnections() by one.
   * TODO(mattklein123): re-visit the connection accounting interface. Make TCP
   * listener to do accounting through these interfaces instead of directly
   * access the counter.
   */
  virtual void incNumConnections() PURE;

  /**
   * Decrement the return value of numConnections() by one.
   */
  virtual void decNumConnections() PURE;

  /**
   * Adds a listener to the handler, optionally replacing the existing listener. When replacing with
   * a config that has more addresses than the existing listener listens on, it also adds listeners
   * for the addresses that the existing listener does not listen on. The addresses that the new
   * config removes must therefore be stopped by stopListenerAddresses() beforehand.
   * @param overridden_listener tag of the existing listener. nullopt if no previous listener.
   * @param config listener configuration options.
   * @param runtime the runtime for the server.
   * @param random a random number generator.
   */
  virtual void addListener(std::optional<uint64_t> overridden_listener, ListenerConfig& config,
                           Runtime::Loader& runtime, Random::RandomGenerator& random) PURE;

  /**
   * Remove listeners using the listener tag as a key. All connections owned by the removed
   * listeners will be closed.
   * @param listener_tag supplies the tag passed to addListener().
   */
  virtual void removeListeners(uint64_t listener_tag) PURE;

  /**
   * Remove the filter chains and the connections in the listener. All connections owned
   * by the filter chains will be closed. Once all the connections are destroyed(connections
   * could be deferred deleted!), invoke the completion.
   * @param listener_tag supplies the tag passed to addListener().
   * @param filter_chains supplies the filter chains to be removed.
   */
  virtual void removeFilterChains(uint64_t listener_tag,
                                  const std::list<const FilterChain*>& filter_chains,
                                  std::function<void()> completion) PURE;

  /**
   * Stop listeners using the listener tag as a key. This will not close any connections and is used
   * for draining.
   * @param listener_tag supplies the tag passed to addListener().
   * @param options additional options to be passed through to shutdownListener.
   */
  virtual void stopListeners(uint64_t listener_tag,
                             const Network::ExtraShutdownListenerOptions& options) PURE;

  /**
   * Notify the connections in the given filter chains that they are being drained. This is
   * intended to be invoked at the start of a filter-chain drain sequence (before the drain
   * timer expires and connections are forcibly closed). It does not close connections.
   * @param listener_tag supplies the tag passed to addListener().
   * @param filter_chains supplies the filter chains whose connections should be notified.
   * @param drain_event describes the drain sequence (start time and strategy).
   */
  virtual void onFilterChainDrain(uint64_t listener_tag,
                                  const std::list<const FilterChain*>& filter_chains,
                                  ConnectionDrainEvent drain_event) PURE;

  /**
   * Notify all connections belonging to the listener with the given tag that they are being
   * drained. Does not close any connections.
   * @param listener_tag supplies the tag passed to addListener().
   * @param drain_event describes the drain sequence (start time and strategy).
   */
  virtual void onListenerDrain(uint64_t listener_tag, ConnectionDrainEvent drain_event) PURE;

  /**
   * Stop accepting new connections on the addresses that an in place update removed from a
   * listener. The listeners of the addresses keep using the replaced listener config, which must
   * outlive them, until removeListenerAddresses() or removeListeners() removes them.
   * onListenerAddressesDrain() notifies their connections that they are being drained, and
   * removeFilterChains() also closes their connections that use the removed filter chains.
   * @param listener supplies the listener config that the in place update replaced.
   * @param addresses supplies the removed addresses.
   */
  virtual void
  stopListenerAddresses(const ListenerConfig& listener,
                        const std::vector<Address::InstanceConstSharedPtr>& addresses) PURE;

  /**
   * Notify the connections of the addresses that stopListenerAddresses() stopped for the listener
   * config that they are being drained. Does not close any connections.
   * @param listener supplies the listener config passed to stopListenerAddresses().
   * @param drain_event describes the drain sequence (start time and strategy).
   */
  virtual void onListenerAddressesDrain(const ListenerConfig& listener,
                                        ConnectionDrainEvent drain_event) PURE;

  /**
   * Remove the listeners of the addresses that stopListenerAddresses() stopped for the listener
   * config. All connections accepted on them are closed.
   * @param listener supplies the listener config passed to stopListenerAddresses().
   */
  virtual void removeListenerAddresses(const ListenerConfig& listener) PURE;

  /**
   * @param listener_tag supplies the tag passed to addListener().
   * @param filter_chains supplies the filter chains to count the connections of.
   * @return the number of connections of the listener, on its active and stopped addresses, that
   *         use one of the filter chains. A listener that cannot count its connections by filter
   *         chain reports at least one.
   */
  virtual uint64_t numConnectionsOnFilterChains(
      uint64_t listener_tag,
      const absl::flat_hash_set<const FilterChain*>& filter_chains) const PURE;

  /**
   * Stop all listeners. This will not close any connections and is used for draining.
   */
  virtual void stopListeners() PURE;

  /**
   * Disable all listeners. This will not close any connections and is used to temporarily
   * stop accepting connections on all listeners.
   */
  virtual void disableListeners() PURE;

  /**
   * Enable all listeners. This is used to re-enable accepting connections on all listeners
   * after they have been temporarily disabled.
   */
  virtual void enableListeners() PURE;

  /**
   * Set the fraction of connections the listeners should reject.
   * @param reject_fraction a value between 0 (reject none) and 1 (reject all).
   */
  virtual void setListenerRejectFraction(UnitFloat reject_fraction) PURE;

  /**
   * @return the stat prefix used for per-handler stats.
   */
  virtual const std::string& statPrefix() const PURE;

  /**
   * @return the id of the worker this handler runs on, or std::nullopt when the handler is not
   *         owned by a worker thread.
   */
  virtual std::optional<uint32_t> workerId() const PURE;

  /**
   * Close idle HTTP connections.
   */
  virtual void closeIdleHttpConnections(bool is_saturated) PURE;

  /**
   * Used by ConnectionHandler to manage listeners.
   */
  class ActiveListener {
  public:
    virtual ~ActiveListener() = default;

    /**
     * @return the tag value as configured.
     */
    virtual uint64_t listenerTag() PURE;

    /**
     * @return the actual Listener object.
     */
    virtual Listener* listener() PURE;

    /**
     * Temporarily stop listening according to implementation's own definition.
     */
    virtual void pauseListening() PURE;

    /**
     * Resume listening according to implementation's own definition.
     */
    virtual void resumeListening() PURE;

    /**
     * Stop listening according to implementation's own definition.
     * @param options provides extra options that some subset of listeners might
     *                use, e.g. Quic listeners may need to configure packet forwarding
     *                during hot restart.
     */
    virtual void shutdownListener(const ExtraShutdownListenerOptions& options) PURE;

    /**
     * Update the listener config.
     */
    virtual void updateListenerConfig(Network::ListenerConfig& config) PURE;

    /**
     * Called when the given filter chains are about to be removed.
     */
    virtual void onFilterChainDraining(
        const std::list<const Network::FilterChain*>& draining_filter_chains) PURE;

    /**
     * Called at the start of the drain sequence for the given filter chains. Implementations
     * should notify all owned connections that they are being drained (by invoking
     * Network::Connection::onDrain()) so that callbacks registered on those connections can
     * react to the drain (e.g. send GOAWAY). Connections are not closed by this call.
     * @param drain_event describes the drain sequence (start time and strategy).
     */
    virtual void
    onFilterChainDrainStart(const std::list<const Network::FilterChain*>& draining_filter_chains,
                            ConnectionDrainEvent drain_event) PURE;

    /**
     * Called at the start of the drain sequence for the listener as a whole. Implementations
     * should notify all owned connections that they are being drained. Connections are not
     * closed by this call.
     * @param drain_event describes the drain sequence (start time and strategy).
     */
    virtual void onListenerDrainStart(ConnectionDrainEvent drain_event) PURE;

    // New method for handling idle connection closing
    virtual void onCloseIdleHttpConnections(bool /*is_saturated*/) {
      // Default implementation does nothing.
      // Specific listener types (TCP, QUIC) will override this.
    }
  };

  using ActiveListenerPtr = std::unique_ptr<ActiveListener>;

  /**
   * Used by ConnectionHandler to manage UDP listeners.
   */
  class ActiveUdpListener : public virtual ActiveListener, public Network::UdpListenerCallbacks {
  public:
    ~ActiveUdpListener() override = default;

    /**
     * Returns the worker index that ``data`` should be delivered to. The return value must be in
     * the range [0, concurrency).
     */
    virtual uint32_t destination(const Network::UdpRecvData& data) const PURE;
  };

  using ActiveUdpListenerPtr = std::unique_ptr<ActiveUdpListener>;
};

using ConnectionHandlerPtr = std::unique_ptr<ConnectionHandler>;

/**
 * The connection handler from the view of a tcp listener.
 */
class TcpConnectionHandler : public virtual ConnectionHandler {
public:
  virtual Event::Dispatcher& dispatcher() PURE;

  /**
   * Obtain the rebalancer of the tcp listener.
   * @param listener_tag supplies the tag of the tcp listener that was passed to addListener().
   * @param address is used to query the address specific handler.
   * @return BalancedConnectionHandlerOptRef the balancer attached to the listener. `nullopt` if
   * listener doesn't exist or rebalancer doesn't exist.
   */
  virtual BalancedConnectionHandlerOptRef
  getBalancedHandlerByTag(uint64_t listener_tag, const Network::Address::Instance& address) PURE;

  /**
   * Obtain the rebalancer of the tcp listener.
   * @param address supplies the address of the tcp listener.
   * @return BalancedConnectionHandlerOptRef the balancer attached to the listener. ``nullopt`` if
   * listener doesn't exist or rebalancer doesn't exist.
   */
  virtual BalancedConnectionHandlerOptRef
  getBalancedHandlerByAddress(const Network::Address::Instance& address) PURE;

  /**
   * Creates a TCP listener on a specific port.
   * @param socket supplies the socket to listen on.
   * @param cb supplies the callbacks to invoke for listener events.
   * @param runtime supplies the runtime for this server.
   * @param listener_config configuration for the TCP listener to be created.
   * @return Network::ListenerPtr a new listener that is owned by the caller.
   */
  virtual Network::ListenerPtr
  createListener(Network::SocketSharedPtr&& socket, Network::TcpListenerCallbacks& cb,
                 Runtime::Loader& runtime, Random::RandomGenerator& random,
                 const Network::ListenerConfig& listener_config,
                 Server::ThreadLocalOverloadStateOptRef overload_state) PURE;
};

/**
 * The connection handler from the view of a udp listener.
 */
class UdpConnectionHandler : public virtual ConnectionHandler {
public:
  /**
   * Get the ``UdpListenerCallbacks`` associated with ``listener_tag`` and ``address``. This will be
   * std::nullopt for non-UDP listeners and for ``listener_tag`` values that have already been
   * removed.
   */
  virtual UdpListenerCallbacksOptRef
  getUdpListenerCallbacks(uint64_t listener_tag, const Network::Address::Instance& address) PURE;
};

/**
 * A registered factory interface to create different kinds of ActiveUdpListener.
 */
class ActiveUdpListenerFactory {
public:
  virtual ~ActiveUdpListenerFactory() = default;

  /**
   * Creates an ActiveUdpListener object and a corresponding UdpListener
   * according to given config.
   * @param runtime the runtime for this server.
   * @param worker_index The index of the worker this listener is being created on.
   * @param parent is the owner of the created ActiveListener objects.
   * @param listen_socket_ptr is the UDP socket.
   * @param dispatcher is used to create actual UDP listener.
   * @param config provides information needed to create ActiveUdpListener and
   * UdpListener objects.
   * @return the ActiveUdpListener created.
   */
  virtual ConnectionHandler::ActiveUdpListenerPtr
  createActiveUdpListener(Runtime::Loader& runtime, uint32_t worker_index,
                          UdpConnectionHandler& parent,
                          Network::SocketSharedPtr&& listen_socket_ptr,
                          Event::Dispatcher& dispatcher, Network::ListenerConfig& config) PURE;

  /**
   * @return true if the UDP passing through listener doesn't form stateful connections.
   */
  virtual bool isTransportConnectionless() const PURE;

  /**
   * @return socket options specific to this factory that should be applied to all sockets.
   */
  virtual const Network::Socket::OptionsSharedPtr& socketOptions() const PURE;

  /**
   * Initializes routing of UDP packets to the correct worker. Called once when a listener is added
   * or updated, after the listen sockets are created. Implementations may register init targets
   * with the listener's init manager.
   * Only called if envoy.restart_features.defer_worker_routing_init is enabled.
   * @param listen_socket_factories the listener's socket factories, one per address.
   * @return a status indicating if an error occurred.
   */
  virtual absl::Status initializeWorkerRouting(
      absl::Span<const Network::ListenSocketFactoryPtr> listen_socket_factories) PURE;

  /**
   * Selects the worker for a packet that a hot restart parent forwarded to this instance. Called on
   * the main thread, possibly before initializeWorkerRouting().
   * @param packet supplies the UDP payload.
   * @param parent_worker_index supplies the index of the parent's worker that forwarded the packet.
   * The parent may have more workers than this instance.
   * @return the index of the worker to deliver the packet to, or parent_worker_index if the packet
   * does not determine one.
   */
  virtual uint32_t selectForwardedPacketWorker(const Buffer::Instance& packet,
                                               uint32_t parent_worker_index) const PURE;
};

using ActiveUdpListenerFactoryPtr = std::unique_ptr<ActiveUdpListenerFactory>;

/**
 * Internal listener callbacks.
 */
class InternalListener : public virtual ConnectionHandler::ActiveListener {
public:
  /**
   * Called when a new connection is accepted.
   * @param socket supplies the socket that is moved into the callee.
   */
  virtual void onAccept(ConnectionSocketPtr&& socket) PURE;
};

using InternalListenerPtr = std::unique_ptr<InternalListener>;
using InternalListenerOptRef = OptRef<InternalListener>;

/**
 * The query interface of the registered internal listener callbacks.
 */
class InternalListenerManager {
public:
  virtual ~InternalListenerManager() = default;

  /**
   * Return the internal listener binding the listener address.
   *
   * @param listen_address the internal address of the expected internal listener.
   */
  virtual InternalListenerOptRef
  findByAddress(const Address::InstanceConstSharedPtr& listen_address) PURE;
};

using InternalListenerManagerOptRef = OptRef<InternalListenerManager>;

// The thread local registry.
class LocalInternalListenerRegistry {
public:
  virtual ~LocalInternalListenerRegistry() = default;

  // Set the internal listener manager which maintains life of internal listeners. Called by
  // connection handler.
  virtual void setInternalListenerManager(InternalListenerManager& internal_listener_manager) PURE;

  // Get the internal listener manager to obtain a listener. Called by client connection factory.
  virtual InternalListenerManagerOptRef getInternalListenerManager() PURE;

  // Create a new active internal listener. Called by the server connection handler.
  virtual InternalListenerPtr createActiveInternalListener(ConnectionHandler& conn_handler,
                                                           ListenerConfig& config,
                                                           Event::Dispatcher& dispatcher) PURE;
};

// The central internal listener registry interface providing the thread local accessor.
class InternalListenerRegistry {
public:
  virtual ~InternalListenerRegistry() = default;

  /**
   * @return The thread local registry.
   */
  virtual LocalInternalListenerRegistry* getLocalRegistry() PURE;
};

} // namespace Network
} // namespace Envoy
