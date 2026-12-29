#pragma once

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/common/random_generator.h"
#include "envoy/network/connection_handler.h"
#include "envoy/network/filter.h"
#include "envoy/network/listener.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/guarddog.h"
#include "envoy/server/overload/overload_manager.h"
#include "envoy/stats/scope.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Server {

/**
 * Interface for a threaded connection handling worker. All routines are thread safe.
 */
class Worker {
public:
  virtual ~Worker() = default;

  /**
   * Completion called when a listener has been added on a worker and is listening for new
   * connections.
   */
  using AddListenerCompletion = std::function<void()>;

  /**
   * Add a listener to the worker and replace the previous listener if any. If the previous listener
   * doesn't exist, the behavior should be equivalent to add a new listener. When replacing, the
   * addresses that the new listener removes must be stopped by stopListenerAddresses() beforehand.
   * @param overridden_listener The previous listener tag to be replaced. nullopt if it's a new
   * listener.
   * @param listener supplies the listener to add.
   * @param completion supplies the completion to call when the listener has been added (or not) on
   *                   the worker.
   * @param runtime, supplies the runtime for the server
   * @param random, supplies a random number generator
   */
  virtual void addListener(std::optional<uint64_t> overridden_listener,
                           Network::ListenerConfig& listener, AddListenerCompletion completion,
                           Runtime::Loader& runtime, Random::RandomGenerator& random) PURE;

  /**
   * @return uint64_t the number of connections across all listeners that the worker owns.
   */
  virtual uint64_t numConnections() const PURE;

  /**
   * Start the worker thread.
   * @param guard_dog supplies the optional guard dog to use for thread watching.
   * @param cb a callback to run when the worker thread starts running.
   * @param cpu_id an optional CPU to pin the worker thread to for CPU locality.
   */
  virtual void start(OptRef<GuardDog> guard_dog, const std::function<void()>& cb,
                     std::optional<uint32_t> cpu_id) PURE;

  /**
   * Initialize stats for this worker's dispatcher, if available. The worker will output
   * thread-specific stats under the given scope.
   * @param scope the scope to contain the new per-dispatcher stats created here.
   */
  virtual void initializeStats(Stats::Scope& scope) PURE;

  /**
   * Stop the worker thread.
   */
  virtual void stop() PURE;

  /**
   * Remove a listener from the worker.
   * @param listener supplies the listener to remove.
   * @param completion supplies the completion to be called when the listener has been removed.
   *        This completion is called on the worker thread. No locking is performed by the worker.
   */
  virtual void removeListener(Network::ListenerConfig& listener,
                              std::function<void()> completion) PURE;
  /**
   * Remove the stale filter chains of the given listener but leave the listener running.
   * @param listener_tag supplies the tag passed to addListener().
   * @param filter_chains supplies the filter chains to be removed.
   * @param completion supplies the completion to be called when the listener removed all the
   * untracked connections. This completion is called on the worker thread. No locking is performed
   * by the worker.
   */
  virtual void removeFilterChains(uint64_t listener_tag,
                                  const std::list<const Network::FilterChain*>& filter_chains,
                                  std::function<void()> completion) PURE;

  /**
   * Stop a listener from accepting new connections. This is used for server draining.
   * @param listener supplies the listener to stop.
   * @param options additional options to be passed through to shutdownListener.
   * @param completion supplies the completion to be called when the listener has stopped
   * accepting new connections. This completion is called on the worker thread. No locking is
   * performed by the worker.
   */
  virtual void stopListener(Network::ListenerConfig& listener,
                            const Network::ExtraShutdownListenerOptions& options,
                            std::function<void()> completion) PURE;

  /**
   * Notify all connections in the given filter chains of the listener that they are being
   * drained. This is intended to be invoked at the start of a drain sequence (before the
   * drain timer expires). Connections are not closed. This is a fire-and-forget operation
   * that is posted to the worker's dispatcher.
   * @param listener_tag supplies the tag passed to addListener().
   * @param filter_chains supplies the filter chains whose connections should be notified.
   * @param drain_event describes the drain sequence (start time and strategy), captured
   *        once on the main thread so all connections share a consistent drain timeline.
   */
  virtual void onFilterChainDrain(uint64_t listener_tag,
                                  const std::list<const Network::FilterChain*>& filter_chains,
                                  Network::ConnectionDrainEvent drain_event) PURE;

  /**
   * Notify all connections of the given listener that they are being drained. Connections
   * are not closed. This is a fire-and-forget operation that is posted to the worker's
   * dispatcher.
   * @param listener_tag supplies the tag passed to addListener() of the listener whose connections
   *        should be notified.
   * @param drain_event describes the drain sequence (start time and strategy), captured
   *        once on the main thread so all connections share a consistent drain timeline.
   */
  virtual void onListenerDrain(uint64_t listener_tag,
                               Network::ConnectionDrainEvent drain_event) PURE;

  /**
   * Stop accepting new connections on the addresses that an in place update removed from a
   * listener. The listeners of the addresses keep using the replaced listener, which must outlive
   * them, until removeListenerAddresses() or removeListener() removes them.
   * onListenerAddressesDrain() notifies their connections that they are being drained.
   * @param listener supplies the listener that the in place update replaced.
   * @param addresses supplies the removed addresses.
   * @param completion supplies the completion to be called when the worker has stopped accepting
   * new connections on the addresses. This completion is called on the worker thread. No locking
   * is performed by the worker.
   */
  virtual void
  stopListenerAddresses(const Network::ListenerConfig& listener,
                        const std::vector<Network::Address::InstanceConstSharedPtr>& addresses,
                        std::function<void()> completion) PURE;

  /**
   * Notify the connections of the addresses that stopListenerAddresses() stopped for the listener
   * that they are being drained. Connections are not closed. This is a fire-and-forget operation
   * that is posted to the worker's dispatcher, so the listener must outlive it.
   * @param listener supplies the listener passed to stopListenerAddresses().
   * @param drain_event describes the drain sequence (start time and strategy), captured
   *        once on the main thread so all connections share a consistent drain timeline.
   */
  virtual void onListenerAddressesDrain(const Network::ListenerConfig& listener,
                                        Network::ConnectionDrainEvent drain_event) PURE;

  /**
   * Remove the listeners of the addresses that stopListenerAddresses() stopped for the listener and
   * close the connections accepted on them. This is a fire-and-forget operation that is posted to
   * the worker's dispatcher, so the listener must outlive it.
   * @param listener supplies the listener passed to stopListenerAddresses().
   */
  virtual void removeListenerAddresses(const Network::ListenerConfig& listener) PURE;

  /**
   * Count the connections of the listener with the given tag that use one of the filter chains.
   * @param listener_tag supplies the tag passed to addListener(). A tag the worker does not know
   * counts 0.
   * @param filter_chains supplies the filter chains to count the connections of.
   * @param on_count supplies the callback that receives the count. It is called on the worker
   * thread, and not at all if the worker stops first. No locking is performed by the worker.
   */
  virtual void countFilterChainConnections(
      uint64_t listener_tag,
      std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>> filter_chains,
      std::function<void(uint64_t)> on_count) PURE;
};

using WorkerPtr = std::unique_ptr<Worker>;

/**
 * Factory for creating workers.
 */
class WorkerFactory {
public:
  virtual ~WorkerFactory() = default;

  /**
   * @param index supplies the index of the worker, in the range of [0, concurrency).
   * @param overload_manager supplies the server's overload manager.
   * @param null_overload_manager supplies the server's null overload manager for conditions where
   * overload manager is disabled.
   * @param worker_name supplies the name of the worker, used for per-worker stats.
   * @return WorkerPtr a new worker.
   */
  virtual WorkerPtr createWorker(uint32_t index, OverloadManager& overload_manager,
                                 OverloadManager& null_overload_manager,
                                 const std::string& worker_name) PURE;
};

} // namespace Server
} // namespace Envoy
