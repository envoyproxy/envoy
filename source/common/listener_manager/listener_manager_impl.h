#pragma once

#include <memory>
#include <set>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/network/filter.h"
#include "envoy/network/listen_socket.h"
#include "envoy/server/api_listener.h"
#include "envoy/server/filter_config.h"
#include "envoy/server/instance.h"
#include "envoy/server/listener_manager.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/server/worker.h"
#include "envoy/stats/scope.h"

#include "source/common/common/cleanup.h"
#include "source/common/config/well_known_names.h"
#include "source/common/filter/config_discovery_impl.h"
#include "source/common/listener_manager/filter_chain_factory_context_callback.h"
#include "source/common/listener_manager/filter_chain_manager_impl.h"
#include "source/common/listener_manager/lds_api.h"
#include "source/common/listener_manager/listener_impl.h"
#include "source/common/quic/quic_stat_names.h"
#include "source/server/listener_manager_factory.h"

#include "absl/types/span.h"

namespace Envoy {
namespace Server {

namespace Configuration {
using TransportSocketFactoryContextImpl = Server::GenericFactoryContextImpl;
}

/**
 * Prod implementation of ListenerComponentFactory that creates real sockets and attempts to fetch
 * sockets from the parent process via the hot restarter. The filter factory list is created from
 * statically registered filters.
 */
class ProdListenerComponentFactory : public ListenerComponentFactory,
                                     Logger::Loggable<Logger::Id::config> {
public:
  ProdListenerComponentFactory(Instance& server)
      : server_(server), network_config_provider_manager_(
                             std::make_shared<Filter::NetworkFilterConfigProviderManagerImpl>()),
        tcp_listener_config_provider_manager_(
            std::make_shared<Filter::TcpListenerFilterConfigProviderManagerImpl>()),
        quic_listener_config_provider_manager_(
            std::make_shared<Filter::QuicListenerFilterConfigProviderManagerImpl>()) {}
  /**
   * Static worker for createNetworkFilterFactoryList() that can be used directly in tests.
   */
  static absl::StatusOr<Filter::NetworkFilterFactoriesList> createNetworkFilterFactoryListImpl(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>& filters,
      Configuration::FilterChainFactoryContext& filter_chain_factory_context,
      Filter::NetworkFilterConfigProviderManagerImpl& config_provider_manager);

  /**
   * Static worker for createListenerFilterFactoryList() that can be used directly in tests.
   */
  static absl::StatusOr<Filter::ListenerFilterFactoriesList> createListenerFilterFactoryListImpl(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context,
      Filter::TcpListenerFilterConfigProviderManagerImpl& config_provider_manager);

  /**
   * Static worker for createUdpListenerFilterFactoryList() that can be used directly in tests.
   */
  static absl::StatusOr<std::vector<Network::UdpListenerFilterFactoryCb>>
  createUdpListenerFilterFactoryListImpl(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context);

  /**
   * Static worker for createQuicListenerFilterFactoryList() that can be used directly in tests.
   */
  static absl::StatusOr<Filter::QuicListenerFilterFactoriesList>
  createQuicListenerFilterFactoryListImpl(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context,
      Filter::QuicListenerFilterConfigProviderManagerImpl& config_provider_manager);

  static Network::ListenerFilterMatcherSharedPtr
  createListenerFilterMatcher(const envoy::config::listener::v3::ListenerFilter& listener_filter);

  // Server::ListenerComponentFactory
  LdsApiPtr createLdsApi(const envoy::config::core::v3::ConfigSource& lds_config,
                         const xds::core::v3::ResourceLocator* lds_resources_locator) override {
    return std::make_unique<LdsApiImpl>(
        lds_config, lds_resources_locator, server_.clusterManager(), server_.initManager(),
        *server_.stats().rootScope(), server_.listenerManager(),
        server_.messageValidationContext().dynamicValidationVisitor(),
        server_.api().randomGenerator());
  }
  absl::StatusOr<Filter::NetworkFilterFactoriesList> createNetworkFilterFactoryList(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>& filters,
      Server::Configuration::FilterChainFactoryContext& filter_chain_factory_context) override {
    return createNetworkFilterFactoryListImpl(filters, filter_chain_factory_context,
                                              *network_config_provider_manager_);
  }
  absl::StatusOr<Filter::ListenerFilterFactoriesList> createListenerFilterFactoryList(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context) override {
    return createListenerFilterFactoryListImpl(filters, context,
                                               *tcp_listener_config_provider_manager_);
  }
  absl::StatusOr<std::vector<Network::UdpListenerFilterFactoryCb>>
  createUdpListenerFilterFactoryList(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context) override {
    return createUdpListenerFilterFactoryListImpl(filters, context);
  }
  absl::StatusOr<Filter::QuicListenerFilterFactoriesList> createQuicListenerFilterFactoryList(
      const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>& filters,
      Configuration::ListenerFactoryContext& context) override {
    return createQuicListenerFilterFactoryListImpl(filters, context,
                                                   *quic_listener_config_provider_manager_);
  }
  absl::StatusOr<Network::SocketSharedPtr> createListenSocket(
      Network::Address::InstanceConstSharedPtr address, Network::Socket::Type socket_type,
      const Network::Socket::OptionsSharedPtr& options, BindType bind_type,
      const Network::SocketCreationOptions& creation_options, uint32_t worker_index) override;

  DrainManagerPtr
  createDrainManager(envoy::config::listener::v3::Listener::DrainType drain_type) override;
  uint64_t nextListenerTag() override { return next_listener_tag_++; }
  Filter::TcpListenerFilterConfigProviderManagerImpl*
  getTcpListenerConfigProviderManager() override {
    return tcp_listener_config_provider_manager_.get();
  }

protected:
  // Creates the listen socket in the current network namespace. With `try_parent_socket` the hot
  // restart parent is first asked for an existing socket for the address.
  absl::StatusOr<Network::SocketSharedPtr>
  createListenSocketInternal(Network::Address::InstanceConstSharedPtr address,
                             Network::Socket::Type socket_type,
                             const Network::Socket::OptionsSharedPtr& options, BindType bind_type,
                             const Network::SocketCreationOptions& creation_options,
                             uint32_t worker_index, bool try_parent_socket);

private:
  // Requests the listen socket for an IP `address` from the hot restart parent. Returns nullptr
  // when the parent has no socket to hand over, or when a reuse port listener needs a socket of
  // another IPV6_V6ONLY mode and the parent's socket uses reuse port too.
  Network::SocketSharedPtr duplicateParentListenSocket(
      const Network::Address::InstanceConstSharedPtr& address, Network::Socket::Type socket_type,
      const Network::Socket::OptionsSharedPtr& options, BindType bind_type, uint32_t worker_index);

  Instance& server_;
  uint64_t next_listener_tag_{1};
  std::shared_ptr<Filter::NetworkFilterConfigProviderManagerImpl> network_config_provider_manager_;
  std::shared_ptr<Filter::TcpListenerFilterConfigProviderManagerImpl>
      tcp_listener_config_provider_manager_;
  std::shared_ptr<Filter::QuicListenerFilterConfigProviderManagerImpl>
      quic_listener_config_provider_manager_;
};

class ListenerImpl;
using ListenerImplPtr = std::unique_ptr<ListenerImpl>;

/**
 * All listener manager stats. @see stats_macros.h
 */
#define ALL_LISTENER_MANAGER_STATS(COUNTER, GAUGE)                                                 \
  COUNTER(listener_added)                                                                          \
  COUNTER(listener_create_failure)                                                                 \
  COUNTER(listener_create_success)                                                                 \
  COUNTER(listener_in_place_updated)                                                               \
  COUNTER(listener_modified)                                                                       \
  COUNTER(listener_removed)                                                                        \
  COUNTER(listener_stopped)                                                                        \
  GAUGE(total_filter_chains_draining, NeverImport)                                                 \
  GAUGE(total_listener_addresses_draining, NeverImport)                                            \
  GAUGE(total_listeners_active, NeverImport)                                                       \
  GAUGE(total_listeners_draining, NeverImport)                                                     \
  GAUGE(total_listeners_warming, NeverImport)                                                      \
  GAUGE(workers_started, NeverImport)                                                              \
  GAUGE(workers_pinned, NeverImport)

/**
 * Struct definition for all listener manager stats. @see stats_macros.h
 */
struct ListenerManagerStats {
  ALL_LISTENER_MANAGER_STATS(GENERATE_COUNTER_STRUCT, GENERATE_GAUGE_STRUCT)
};

/**
 * Provides the draining filter chains and the functionality to schedule listener destroy.
 */
class DrainingFilterChainsManager {
public:
  DrainingFilterChainsManager(ListenerImplPtr&& draining_listener, uint64_t workers_pending_removal,
                              uint32_t num_draining_addresses);
  DrainingFilterChainsManager(
      std::vector<Network::DrainableFilterChainSharedPtr>&& draining_filter_chains,
      uint64_t listener_tag, uint64_t workers_pending_removal);
  uint64_t getDrainingListenerTag() const { return listener_tag_; }
  const std::list<const Network::FilterChain*>& getDrainingFilterChains() const {
    return draining_filter_chains_;
  }
  OptRef<ListenerImpl> getDrainingListener() const {
    return makeOptRefFromPtr(draining_listener_.get());
  }
  uint64_t decWorkersPendingRemoval() { return --workers_pending_removal_; }

  // Schedule listener destroy.
  void startDrainSequence(std::chrono::seconds drain_time, Event::Dispatcher& dispatcher,
                          std::function<void()> completion) {
    drain_sequence_completion_ = completion;
    ASSERT(!drain_timer_);

    drain_timer_ = dispatcher.createTimer([this]() -> void { drain_sequence_completion_(); });
    drain_timer_->enableTimer(drain_time);
  }

  // Completes the drain sequence now instead of at the end of the drain time. It does nothing once
  // the drain sequence completed.
  void completeDrainSequenceEarly() {
    if (drain_timer_ != nullptr && drain_timer_->enabled()) {
      drain_timer_->disableTimer();
      drain_sequence_completion_();
    }
  }

  // Sets the check that scheduleIdleCheck() runs on the main thread while the group exists.
  void setIdleCheck(Event::Dispatcher& dispatcher, std::function<void()> check) {
    idle_check_timer_ = dispatcher.createTimer(std::move(check));
  }
  void scheduleIdleCheck(std::chrono::milliseconds delay) { idle_check_timer_->enableTimer(delay); }

  // Expires when the group is destroyed, so that callbacks posted from the workers can tell.
  std::weak_ptr<bool> aliveToken() const { return alive_; }

  // Used by the in-place LDS update.
  void addFilterChainToDrain(const Network::FilterChain& filter_chain) {
    draining_filter_chains_.push_back(&filter_chain);
  }

  // Used by the in-place LDS update for an FCDS filter chain, which the listener does not own.
  void addFilterChainToDrain(Network::DrainableFilterChainSharedPtr&& filter_chain) {
    draining_filter_chains_.push_back(filter_chain.get());
    draining_filter_chain_shared_ptrs_.push_back(std::move(filter_chain));
  }

  // Excludes the given FCDS filter chains from the removal when the drain completes, unless the
  // workers already got the filter chains to remove, and returns the number of filter chains that
  // it newly excludes.
  uint32_t keepFilterChains(const absl::flat_hash_set<const Network::FilterChain*>& filter_chains);

  // The filter chains whose connections are removed when the drain completes. It must be called
  // only once, since the workers keep a reference to the list.
  const std::list<const Network::FilterChain*>& buildRemovedFilterChains();

  uint32_t numDrainingFilterChains() const {
    return draining_filter_chains_.size() - kept_filter_chains_.size();
  }

  // The filter chains whose connections are removed when the drain completes, if it completed now.
  absl::flat_hash_set<const Network::FilterChain*> liveDrainingFilterChains() const {
    absl::flat_hash_set<const Network::FilterChain*> filter_chains;
    for (const Network::FilterChain* filter_chain : draining_filter_chains_) {
      if (!kept_filter_chains_.contains(filter_chain)) {
        filter_chains.insert(filter_chain);
      }
    }
    return filter_chains;
  }

  // The number of addresses of the draining listener that the in place update stopped, which are
  // removed when the drain completes.
  uint32_t numDrainingAddresses() const { return num_draining_addresses_; }

private:
  ListenerImplPtr draining_listener_;
  const uint64_t listener_tag_;
  const uint32_t num_draining_addresses_{};
  std::list<const Network::FilterChain*> draining_filter_chains_;

  // Extends the lifetime of the FCDS filter chains, which no listener owns.
  std::vector<Network::DrainableFilterChainSharedPtr> draining_filter_chain_shared_ptrs_;
  absl::flat_hash_set<const Network::FilterChain*> kept_filter_chains_;
  std::list<const Network::FilterChain*> removed_filter_chains_;
  bool removed_filter_chains_built_{false};

  uint64_t workers_pending_removal_;
  Event::TimerPtr drain_timer_;
  std::function<void()> drain_sequence_completion_;
  Event::TimerPtr idle_check_timer_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

/**
 * Implementation of ListenerManager.
 */
class ListenerManagerImpl : public ListenerManager,
                            public FcdsListenerManagerCallbacks,
                            Logger::Loggable<Logger::Id::config> {
public:
  ListenerManagerImpl(Instance& server, std::unique_ptr<ListenerComponentFactory>&& factory,
                      WorkerFactory& worker_factory, bool enable_dispatcher_stats,
                      Quic::QuicStatNames& quic_stat_names);

  void onListenerWarmed(ListenerImpl& listener);
  void inPlaceFilterChainUpdate(ListenerImpl& listener);

  // Server::ListenerManager
  absl::StatusOr<bool> addOrUpdateListener(const envoy::config::listener::v3::Listener& config,
                                           const std::string& version_info,
                                           bool added_via_api) override;
  void createLdsApi(const envoy::config::core::v3::ConfigSource& lds_config,
                    const xds::core::v3::ResourceLocator* lds_resources_locator) override {
    ASSERT(lds_api_ == nullptr);
    lds_api_ = factory_->createLdsApi(lds_config, lds_resources_locator);
  }
  std::vector<std::reference_wrapper<Network::ListenerConfig>>
  listeners(ListenerState state = ListenerState::ACTIVE) override;
  uint64_t numConnections() const override;
  bool removeListener(const std::string& listener_name) override;
  absl::Status startWorkers(OptRef<GuardDog> guard_dog, std::function<void()> callback) override;
  void stopListeners(StopListenersType stop_listeners_type,
                     const Network::ExtraShutdownListenerOptions& options,
                     std::function<void()> completion = nullptr) override;
  void onServerDrainStart(Network::DrainDirection direction,
                          Network::ConnectionDrainEvent drain_event) override;
  void stopWorkers() override;
  void beginListenerUpdate() override { lds_error_state_tracker_.clear(); }
  void endListenerUpdate(FailureStates&& failure_state) override;
  bool isWorkerStarted() override { return workers_started_; }
  Http::Context& httpContext() { return server_.httpContext(); }
  using ListenerManager::apiListener;
  ApiListenerOptRef apiListener() override;
  ListenerUpdateCallbacksHandlePtr
  addListenerUpdateCallbacks(ListenerUpdateCallbacks& callbacks) override;
  absl::StatusOr<bool>
  addOrUpdateFilterChain(const envoy::config::listener::v3::FilterChain& filter_chain) override;
  bool removeFilterChain(absl::string_view name) override;
  void
  drainFilterChains(ListenerImpl& listener,
                    std::vector<Network::DrainableFilterChainSharedPtr>&& draining_filter_chains);

  // Returns the manager of the filter chains that the listeners with fcds_config find by name.
  std::shared_ptr<FcdsSharedFilterChainManager> fcdsSharedFilterChainManager();

  Quic::QuicStatNames& quicStatNames() { return quic_stat_names_; }

  // Returns the per-worker CPU assignment used to pin worker threads, mapping worker i to entry i.
  // The result is computed once and cached. It is empty when worker CPU affinity is disabled or the
  // worker count exceeds the available CPUs, in which case no worker is pinned.
  absl::Span<const uint32_t> workerCpus();

  // Returns true when reuse port BPF CPU steering can be used, that is every worker is pinned to a
  // CPU and the kernel supports the steering program. The result is computed once and cached.
  bool reusePortBpfCpuSteeringSupported();

  Instance& server_;
  std::unique_ptr<ListenerComponentFactory> factory_;

private:
  struct ListenerUpdateCallbacksHandleImpl : public ListenerUpdateCallbacksHandle,
                                             RaiiListElement<ListenerUpdateCallbacks*> {
    ListenerUpdateCallbacksHandleImpl(ListenerUpdateCallbacks& cb,
                                      std::list<ListenerUpdateCallbacks*>& parent)
        : RaiiListElement<ListenerUpdateCallbacks*>(parent, &cb) {}
  };

  using ListenerList = std::list<ListenerImplPtr>;
  /**
   * Callback invoked when a listener initialization is completed on worker.
   */
  using ListenerCompletionCallback = std::function<void()>;

  absl::StatusOr<bool>
  addOrUpdateListenerInternal(const envoy::config::listener::v3::Listener& config,
                              const std::string& version_info, bool added_via_api,
                              const std::string& name);
  bool removeListenerInternal(const std::string& listener_name, bool dynamic_listeners_only);

  struct DrainingListener {
    DrainingListener(ListenerImplPtr&& listener, uint64_t workers_pending_removal)
        : listener_(std::move(listener)), workers_pending_removal_(workers_pending_removal) {}

    ListenerImplPtr listener_;
    uint64_t workers_pending_removal_;
  };

  bool doFinalPreWorkerListenerInit(ListenerImpl& listener);
  bool
  doFinalPreWorkerListenerInit(ListenerImpl& listener,
                               absl::Span<Network::ListenSocketFactory* const> socket_factories);
  void addListenerToWorker(Worker& worker, std::optional<uint64_t> overridden_listener,
                           ListenerImpl& listener, ListenerCompletionCallback completion_callback);

  /**
   * Stop the workers from accepting connections on the addresses of the given socket factories,
   * which an in place update removed from the listener, and close the sockets once all workers have
   * stopped accepting connections on them.
   * @param listener supplies the listener that the in place update replaced.
   * @param socket_factories supplies the socket factories of the removed addresses.
   */
  void stopListenerAddresses(ListenerImpl& listener,
                             absl::Span<Network::ListenSocketFactory* const> socket_factories);

  ProtobufTypes::MessagePtr dumpListenerConfigs(const Matchers::StringMatcher& name_matcher);
  static ListenerManagerStats generateStats(Stats::Scope& scope);
  static bool hasListenerWithDuplicatedAddress(const ListenerList& list,
                                               const ListenerImpl& listener);
  void updateWarmingActiveGauges() {
    // Using set() avoids a multiple modifiers problem during the multiple processes phase of hot
    // restart.
    stats_.total_listeners_warming_.set(warming_listeners_.size());
    stats_.total_listeners_active_.set(active_listeners_.size());
  }
  bool listenersStopped(const envoy::config::listener::v3::Listener& config) {
    // Currently all listeners in a given direction are stopped because of the way admin
    // drain_listener functionality is implemented. This needs to be revisited, if that changes - if
    // we support drain by listener name,for example.
    return stop_listeners_type_ == StopListenersType::All ||
           (stop_listeners_type_ == StopListenersType::InboundOnly &&
            config.traffic_direction() == envoy::config::core::v3::INBOUND);
  }
  void incListenerCreateFailureStat() {
    // TODO(mattklein123): Now that we no longer create sockets and apply options on workers,
    // this stat is confusingly named and should be more specific, however it's unclear if it's
    // worth changing.
    stats_.listener_create_failure_.inc();
  }

  /**
   * Mark a listener for draining. The listener will no longer be considered active but will remain
   * present to allow connection draining.
   * @param listener supplies the listener to drain.
   */
  void drainListener(ListenerImplPtr&& listener);

  /**
   * Start draining the filter chains that the draining listener uses but new_listener does not.
   * The new listener should have taken over the listener sockets of the kept addresses and some of
   * the filter chains of the draining listener. The earlier drains of the listener that have not
   * completed no longer remove the FCDS filter chains that new_listener uses. This method is used
   * by in place filter chain update.
   * @param draining_listener supplies the listener to be replaced.
   * @param new_listener supplies the new listener config which is going to replace the draining
   * listener.
   * @param num_draining_addresses supplies the number of addresses of the draining listener that
   * the update stopped, which are removed when the drain completes.
   */
  void drainFilterChains(ListenerImplPtr&& draining_listener, ListenerImpl& new_listener,
                         uint32_t num_draining_addresses);

  void drainGroup(std::list<DrainingFilterChainsManager>::iterator draining_group);
  // Completes the drain of the group early once no worker has a connection on its draining filter
  // chains.
  void
  checkDrainingFilterChainsIdle(std::list<DrainingFilterChainsManager>::iterator draining_group);

  /**
   * Stop a listener. The listener will stop accepting new connections and its socket will be
   * closed.
   * @param listener supplies the listener to stop.
   * @param options additional options to be passed through to shutdownListener.
   * @param completion supplies the completion to be called when all workers are stopped accepting
   * new connections. This completion is called on the main thread.
   */
  void stopListener(Network::ListenerConfig& listener,
                    const Network::ExtraShutdownListenerOptions& options,
                    std::function<void()> completion);

  /**
   * Get a listener by name. This routine is used because listeners have inherent order in static
   * configuration and especially for tests. Thus, we can't use a map.
   * @param listeners supplies the listener list to look in.
   * @param name supplies the name to search for.
   */
  ListenerList::iterator getListenerByName(ListenerList& listeners, const std::string& name);

  template <typename F> void notifyListenerCallbacks(F notify_fn);
  void notifyListenerUpdateCallbacks(absl::string_view listener_name,
                                     Network::ListenerConfig& listener_config);
  void notifyListenerRemovalCallbacks(const std::string& listener_name);
  void notifyListenerListenFailureCallbacks(absl::string_view listener_name, bool removed);
  // FcdsListenerManagerCallbacks
  void notifyFilterChainUpdateCallbacks(absl::string_view filter_chain_name) override;

  absl::Status validateNoDuplicatedAddress(const std::string& name,
                                           const ListenerImpl& listener) const;
  absl::Status setNewOrDrainingSocketFactory(const std::string& name, ListenerImpl& listener);
  // Creates the listen socket factory of each address of the listener. An address with a kept
  // socket factory shares its sockets, and one with a cloned socket factory duplicates them,
  // instead of creating new ones.
  absl::Status createListenSocketFactory(
      ListenerImpl& listener,
      absl::Span<Network::ListenSocketFactory* const> kept_socket_factories = {},
      absl::Span<Network::ListenSocketFactory* const> cloned_socket_factories = {});
  // Returns the socket factory of the warming listener that the in place update of the listener
  // replaces, if ListenerImpl::reusableSocketFactory() accepts it for the address at the index, or
  // nullptr.
  Network::ListenSocketFactory* warmingVersionSocketFactory(const ListenerImpl& listener,
                                                            uint32_t address_index);
  // Returns the socket factory of a listener that an earlier in place update of the listener
  // replaced, if ListenerImpl::reusableSocketFactory() accepts it for the address at the index, or
  // nullptr.
  Network::ListenSocketFactory* drainingVersionSocketFactory(const ListenerImpl& listener,
                                                             uint32_t address_index);

  void maybeCloseSocketsForListener(ListenerImpl& listener);
  absl::Status setupSocketFactoryForListener(ListenerImpl& new_listener,
                                             const ListenerImpl& existing_listener,
                                             bool in_place_update);

  absl::Status initializeWorkerRoutingForUdpListener(ListenerImpl& new_listener,
                                                     bool in_place_update);

  ApiListenerPtr api_listener_;
  // Active listeners are listeners that are currently accepting new connections on the workers.
  ListenerList active_listeners_;
  // Warming listeners are listeners that may need further initialization via the listener's init
  // manager. For example, RDS, or in the future KDS. Once a listener is done warming it will
  // be transitioned to active.
  ListenerList warming_listeners_;
  // Draining listeners are listeners that are in the process of being drained and removed. They
  // go through two phases where first the workers stop accepting new connections and existing
  // connections are drained. Then after that time period the listener is removed from all workers
  // and any remaining connections are closed.
  std::list<DrainingListener> draining_listeners_;
  std::list<DrainingFilterChainsManager> draining_filter_chains_manager_;

  std::vector<WorkerPtr> workers_;
  // The per-worker CPU assignment, lazily computed and cached by workerCpus(). worker_cpus_[i] is
  // the CPU that worker i is pinned to; the vector is empty when no worker is pinned.
  std::optional<std::vector<uint32_t>> worker_cpus_;
  // Whether reuse port BPF CPU steering is usable, lazily computed and cached by
  // reusePortBpfCpuSteeringSupported().
  std::optional<bool> reuse_port_bpf_cpu_steering_supported_;
  bool workers_started_{};
  std::optional<StopListenersType> stop_listeners_type_;
  Stats::ScopeSharedPtr scope_;
  ListenerManagerStats stats_;
  ConfigTracker::EntryOwnerPtr listeners_config_tracker_entry_;
  LdsApiPtr lds_api_;
  const bool enable_dispatcher_stats_{};
  using UpdateFailureState = envoy::admin::v3::UpdateFailureState;
  absl::flat_hash_map<std::string, std::unique_ptr<UpdateFailureState>> lds_error_state_tracker_;
  FailureStates overall_error_state_;
  Quic::QuicStatNames& quic_stat_names_;
  absl::flat_hash_set<uint64_t> stopped_listener_tags_;
  std::list<ListenerUpdateCallbacks*> update_callbacks_;
  // The subscriptions through which addOrUpdateFilterChain() provides filter chains, by name.
  absl::flat_hash_map<std::string, FcdsLocalSubscriptionHandleSharedPtr> local_filter_chains_;
};

class DefaultListenerManagerFactoryImpl : public ListenerManagerFactory {
public:
  std::unique_ptr<ListenerManager>
  createListenerManager(const Protobuf::Message& config, Instance& server,
                        std::unique_ptr<ListenerComponentFactory>&& factory,
                        WorkerFactory& worker_factory, bool enable_dispatcher_stats,
                        Quic::QuicStatNames& quic_stat_names) override {
    (void)config;
    return std::make_unique<ListenerManagerImpl>(server, std::move(factory), worker_factory,
                                                 enable_dispatcher_stats, quic_stat_names);
  }
  std::string name() const override {
    return Config::ServerExtensionValues::get().DEFAULT_LISTENER;
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::config::bootstrap::v3::ListenerManager>();
  }
};

DECLARE_FACTORY(DefaultListenerManagerFactoryImpl);

} // namespace Server
} // namespace Envoy
