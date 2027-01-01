#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/common/optref.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/dispatcher_thread_deletable.h"
#include "envoy/event/timer.h"
#include "envoy/extensions/clusters/dynamic_modules/v3/cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_modules/v3/cluster.pb.validate.h"
#include "envoy/http/async_client.h"
#include "envoy/server/lifecycle_notifier.h"
#include "envoy/stats/scope.h"
#include "envoy/thread_local/thread_local.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/logger.h"
#include "source/common/http/message_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/metric_registry.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicModules {

class PersistentHostSet;

class DynamicModuleCluster;
class DynamicModuleClusterScheduler;
class DynamicModuleClusterTestPeer;

// Function pointer types for the cluster ABI event hooks.
using OnClusterConfigNewType = decltype(&envoy_dynamic_module_on_cluster_config_new);
using OnClusterConfigDestroyType = decltype(&envoy_dynamic_module_on_cluster_config_destroy);
using OnClusterNewType = decltype(&envoy_dynamic_module_on_cluster_new);
using OnClusterInitType = decltype(&envoy_dynamic_module_on_cluster_init);
using OnClusterDestroyType = decltype(&envoy_dynamic_module_on_cluster_destroy);
using OnClusterLbNewType = decltype(&envoy_dynamic_module_on_cluster_lb_new);
using OnClusterLbDestroyType = decltype(&envoy_dynamic_module_on_cluster_lb_destroy);
using OnClusterLbChooseHostType = decltype(&envoy_dynamic_module_on_cluster_lb_choose_host);
using OnClusterLbCancelHostSelectionType =
    decltype(&envoy_dynamic_module_on_cluster_lb_cancel_host_selection);
using OnClusterScheduledType = decltype(&envoy_dynamic_module_on_cluster_scheduled);
using OnClusterWorkerEventType = decltype(&envoy_dynamic_module_on_cluster_worker_event);
using OnClusterWorkerSlotDataDestroyType =
    decltype(&envoy_dynamic_module_on_cluster_worker_slot_data_destroy);
using OnClusterServerInitializedType =
    decltype(&envoy_dynamic_module_on_cluster_server_initialized);
using OnClusterDrainStartedType = decltype(&envoy_dynamic_module_on_cluster_drain_started);
using OnClusterShutdownType = decltype(&envoy_dynamic_module_on_cluster_shutdown);
using OnClusterHttpCalloutDoneType = decltype(&envoy_dynamic_module_on_cluster_http_callout_done);
using OnClusterLbOnHostMembershipUpdateType =
    decltype(&envoy_dynamic_module_on_cluster_lb_on_host_membership_update);
using OnClusterWorkerTimerFiredType = decltype(&envoy_dynamic_module_on_cluster_worker_timer_fired);
using OnClusterLbResumeHostSelectionType =
    decltype(&envoy_dynamic_module_on_cluster_lb_resume_host_selection);

/**
 * Configuration for a dynamic module cluster. This holds the loaded dynamic module, resolved
 * function pointers, the in-module configuration, and metrics storage.
 */
class DynamicModuleClusterConfig {
public:
  /**
   * Creates a new DynamicModuleClusterConfig.
   *
   * @param cluster_name the name identifying the cluster implementation in the module.
   * @param cluster_config the configuration bytes to pass to the module.
   * @param module the loaded dynamic module.
   * @param stats_scope the stats scope for creating custom metrics.
   * @param persistent_host_partitions_allowed whether the module may opt the cluster into
   * persistent host partitions, which requires lb_policy CLUSTER_PROVIDED.
   * @param main_thread_dispatcher the main thread's dispatcher, which destroys the config when its
   * last reference is released on another thread.
   * @return a shared pointer to the config, or an error status.
   */
  static absl::StatusOr<std::shared_ptr<DynamicModuleClusterConfig>>
  create(const std::string& cluster_name, const std::string& cluster_config,
         Envoy::Extensions::DynamicModules::DynamicModulePtr module, Stats::Scope& stats_scope,
         bool persistent_host_partitions_allowed, Event::Dispatcher& main_thread_dispatcher);

  ~DynamicModuleClusterConfig();

  // Function pointers resolved from the dynamic module.
  OnClusterConfigNewType on_cluster_config_new_ = nullptr;
  OnClusterConfigDestroyType on_cluster_config_destroy_ = nullptr;
  OnClusterNewType on_cluster_new_ = nullptr;
  OnClusterInitType on_cluster_init_ = nullptr;
  OnClusterDestroyType on_cluster_destroy_ = nullptr;
  OnClusterLbNewType on_cluster_lb_new_ = nullptr;
  OnClusterLbDestroyType on_cluster_lb_destroy_ = nullptr;
  OnClusterLbChooseHostType on_cluster_lb_choose_host_ = nullptr;
  OnClusterLbCancelHostSelectionType on_cluster_lb_cancel_host_selection_ = nullptr;
  OnClusterScheduledType on_cluster_scheduled_ = nullptr;
  OnClusterWorkerEventType on_cluster_worker_event_ = nullptr;
  OnClusterWorkerSlotDataDestroyType on_cluster_worker_slot_data_destroy_ = nullptr;
  OnClusterServerInitializedType on_cluster_server_initialized_ = nullptr;
  OnClusterDrainStartedType on_cluster_drain_started_ = nullptr;
  OnClusterShutdownType on_cluster_shutdown_ = nullptr;
  OnClusterHttpCalloutDoneType on_cluster_http_callout_done_ = nullptr;
  OnClusterLbOnHostMembershipUpdateType on_cluster_lb_on_host_membership_update_ = nullptr;
  OnClusterWorkerTimerFiredType on_cluster_worker_timer_fired_ = nullptr;
  OnClusterLbResumeHostSelectionType on_cluster_lb_resume_host_selection_ = nullptr;

  // The in-module configuration pointer.
  envoy_dynamic_module_type_cluster_config_module_ptr in_module_config_ = nullptr;

  // Whether the cluster's host sets are PersistentHostSet. Set by the module during
  // on_cluster_config_new or from ClusterConfig.
  bool use_persistent_host_partitions_ = false;
  // Whether the module may set use_persistent_host_partitions_, which requires CLUSTER_PROVIDED.
  const bool persistent_host_partitions_allowed_;
  // Set when the module asked for persistent host partitions and was refused.
  bool persistent_host_partitions_refused_ = false;

  // ----------------------------- Metrics Support -----------------------------
  // The shared registry holding all module-defined metrics.
  Extensions::DynamicModules::MetricRegistry& metrics() { return metrics_; }
  const Extensions::DynamicModules::MetricRegistry& metrics() const { return metrics_; }

  const Stats::ScopeSharedPtr stats_scope_;
  // Shared metrics registry composed from stats_scope_.
  Extensions::DynamicModules::MetricRegistry metrics_;
  // We only allow the module to create stats during on_cluster_config_new, and not later from
  // worker threads, so that we don't have to wrap the metrics registry pool in a lock. Per-request
  // label values use a stack-local Stats::StatNameDynamicPool in the increment callbacks (see
  // abi_impl.cc).
  bool stat_creation_frozen_ = false;

private:
  DynamicModuleClusterConfig(const std::string& cluster_name, const std::string& cluster_config,
                             Envoy::Extensions::DynamicModules::DynamicModulePtr module,
                             Stats::Scope& stats_scope, bool persistent_host_partitions_allowed);

  const std::string cluster_name_;
  const std::string cluster_config_;
  Envoy::Extensions::DynamicModules::DynamicModulePtr dynamic_module_;
};

using DynamicModuleClusterConfigSharedPtr = std::shared_ptr<DynamicModuleClusterConfig>;

/**
 * Handle object to ensure that the destructor of DynamicModuleCluster is called on the main
 * thread.
 */
class DynamicModuleClusterHandle {
public:
  DynamicModuleClusterHandle(std::shared_ptr<DynamicModuleCluster> cluster)
      : cluster_(std::move(cluster)) {}
  ~DynamicModuleClusterHandle();

  // Access the cluster for host lookup during async completion.
  DynamicModuleCluster* cluster() const { return cluster_.get(); }

private:
  std::shared_ptr<DynamicModuleCluster> cluster_;
  friend class DynamicModuleCluster;
  friend class DynamicModuleLoadBalancer;
};

using DynamicModuleClusterHandleSharedPtr = std::shared_ptr<DynamicModuleClusterHandle>;

/**
 * The DynamicModuleCluster delegates host discovery and load balancing to a dynamic module.
 * The module manages hosts via add/remove callbacks and provides its own load balancer.
 */
class DynamicModuleCluster : public Upstream::ClusterImplBase,
                             public Event::DispatcherThreadDeletable,
                             public std::enable_shared_from_this<DynamicModuleCluster> {
public:
  ~DynamicModuleCluster() override;

  // Upstream::Cluster
  Upstream::Cluster::InitializePhase initializePhase() const override {
    return Upstream::Cluster::InitializePhase::Primary;
  }
  void initialize(std::function<absl::Status()> callback) override;

  // Methods called by the dynamic module via ABI callbacks.
  bool addHosts(
      const std::vector<std::string>& addresses, const std::vector<uint32_t>& weights,
      const std::vector<std::string>& regions, const std::vector<std::string>& zones,
      const std::vector<std::string>& sub_zones,
      const std::vector<std::vector<std::tuple<std::string, std::string, std::string>>>& metadata,
      std::vector<Upstream::HostSharedPtr>& result_hosts, uint32_t priority = 0);
  bool addHosts(
      const std::vector<std::string>& addresses, absl::Span<const absl::string_view> hostnames,
      const std::vector<uint32_t>& weights, const std::vector<std::string>& regions,
      const std::vector<std::string>& zones, const std::vector<std::string>& sub_zones,
      const std::vector<std::vector<std::tuple<std::string, std::string, std::string>>>& metadata,
      std::vector<Upstream::HostSharedPtr>& result_hosts, uint32_t priority = 0);
  size_t removeHosts(const std::vector<Upstream::HostSharedPtr>& hosts);
  bool updateHostHealth(Upstream::HostSharedPtr host,
                        envoy_dynamic_module_type_host_health health_status);
  Upstream::HostSharedPtr findHost(void* raw_host_ptr);
  Upstream::HostSharedPtr findHostByAddress(const std::string& address);
  void preInitComplete();
  void usePersistentHostMap();

  /**
   * Called when an event is scheduled via DynamicModuleClusterScheduler::commit.
   */
  void onScheduled(uint64_t event_id);

  /**
   * Posts the module's worker-event hook to every worker dispatcher registered with the server's
   * thread-local engine. Main is excluded. Must be called from the main thread.
   */
  void runOnAllWorkers(uint64_t event_id);

  /**
   * Publishes an opaque module pointer to the cluster's worker thread-local slot. All registered
   * threads observe the same pointer (single-pointer semantics). Any previously published pointer
   * is released through the module's destroy hook. Must be called from the main thread.
   */
  void workerSlotSet(envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data_ptr);

  /**
   * Returns the opaque pointer most recently delivered to the calling thread's slot, or nullptr
   * if the slot has not been populated on this thread.
   */
  envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr workerSlotGet();

  /**
   * Sends an HTTP callout to the specified cluster with the given message.
   * This must be called on the main thread.
   *
   * @param callout_id_out is a pointer to a variable where the callout ID will be stored.
   * @param cluster_name is the name of the cluster to which the callout is sent.
   * @param message is the HTTP request message to send.
   * @param timeout_milliseconds is the timeout for the callout in milliseconds.
   * @return the result of the callout initialization.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  // Accessors.
  const DynamicModuleClusterConfigSharedPtr& config() const { return config_; }
  // The cluster's CDS name (ClusterInfo::name()).
  const std::string& clusterName() const { return info()->name(); }
  envoy_dynamic_module_type_cluster_module_ptr inModuleCluster() const {
    return in_module_cluster_;
  }

protected:
  DynamicModuleCluster(const envoy::config::cluster::v3::Cluster& cluster,
                       DynamicModuleClusterConfigSharedPtr config,
                       Upstream::ClusterFactoryContext& context, absl::Status& creation_status);

  // Upstream::ClusterImplBase.
  void startPreInit() override;
  void reloadHealthyHostsHelper(const Upstream::HostSharedPtr& host) override;

private:
  /**
   * Creates the in-module cluster. The factory calls this once a shared_ptr owns the cluster so
   * that schedulers and callouts created in on_cluster_new can reach it.
   */
  absl::Status initializeInModuleCluster();

  /**
   * Registers server lifecycle callbacks (server_initialized, drain, shutdown).
   */
  void registerLifecycleCallbacks();

  /**
   * Finishes the pre-init phase unless the cluster manager released this cluster.
   */
  void completePreInit();

  // The PersistentHostSet at `priority`, created if missing and given the local locality, so that
  // the caller can change it. Only valid with persistent partitions.
  PersistentHostSet& persistentHostSet(uint32_t priority);
  // Envoy's own locality, if the node has one.
  OptRef<const envoy::config::core::v3::Locality> localLocality() const;
  // Whether the host sets are PersistentHostSet. The factory is fixed once a host set exists.
  bool usesPersistentHostSets() const;
  // Hands `snapshot`, returned by a PersistentHostSet change, to the priority set with its delta.
  void updateHostsFromSnapshot(uint32_t priority, Upstream::HostSetSnapshotConstSharedPtr snapshot,
                               const Upstream::HostVector& hosts_added,
                               const Upstream::HostVector& hosts_removed);
  // Re-partitions `host` in its persistent host set. Returns false, changing nothing, if the
  // cluster has no persistent host sets or the set does not hold `host`.
  bool applyPersistentHealthChange(const Upstream::HostSharedPtr& host);

  friend class DynamicModuleClusterFactory;
  friend class DynamicModuleClusterScheduler;
  friend class DynamicModuleClusterTestPeer;
  friend class DynamicModuleClusterHandle;
  friend class DynamicModuleLoadBalancer;

  /**
   * This implementation of the AsyncClient::Callbacks handles the response from the HTTP callout.
   */
  class HttpCalloutCallback : public Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(DynamicModuleCluster& cluster, uint64_t id)
        : cluster_(cluster), callout_id_(id) {}
    ~HttpCalloutCallback() override = default;

    void onSuccess(const Http::AsyncClient::Request& request,
                   Http::ResponseMessagePtr&& response) override;
    void onFailure(const Http::AsyncClient::Request& request,
                   Http::AsyncClient::FailureReason reason) override;
    void onBeforeFinalizeUpstreamSpan(Envoy::Tracing::Span&,
                                      const Http::ResponseHeaderMap*) override {};

    Http::AsyncClient::Request* request_ = nullptr;

  private:
    // Not owning, so that a callout in flight does not keep a released cluster alive. The cluster
    // cancels its callouts when it is destroyed.
    DynamicModuleCluster& cluster_;
    const uint64_t callout_id_{};
  };

  /**
   * Wrapper for the module-owned opaque pointer stored in worker_slot_. Pins the config (and
   * therefore the underlying DynamicModule .so that owns destroy_fn_) for as long as any wrapper
   * has a live reference; the destructor invokes the destroy hook when the last shared_ptr
   * reference drops.
   */
  class WorkerSlotData : public ThreadLocal::ThreadLocalObject {
  public:
    WorkerSlotData(envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data_ptr,
                   OnClusterWorkerSlotDataDestroyType destroy_fn,
                   DynamicModuleClusterConfigSharedPtr config)
        : data_ptr_(data_ptr), destroy_fn_(destroy_fn), config_(std::move(config)) {}
    ~WorkerSlotData() override {
      if (destroy_fn_ != nullptr) {
        destroy_fn_(data_ptr_);
      }
    }
    envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data() const { return data_ptr_; }

  private:
    envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data_ptr_;
    OnClusterWorkerSlotDataDestroyType destroy_fn_;
    DynamicModuleClusterConfigSharedPtr config_;
  };

  // Allocates worker_slot_ and seeds a null payload.
  void ensureWorkerSlot();

  uint64_t getNextCalloutId() { return next_callout_id_++; }

  DynamicModuleClusterConfigSharedPtr config_;
  envoy_dynamic_module_type_cluster_module_ptr in_module_cluster_{nullptr};
  Event::Dispatcher& dispatcher_;
  Server::Configuration::ServerFactoryContext& server_context_;

  // Map from raw host pointer to shared pointer for lookup in chooseHost.
  absl::Mutex host_map_lock_;
  absl::flat_hash_map<void*, Upstream::HostSharedPtr> host_map_ ABSL_GUARDED_BY(host_map_lock_);

  // Handle for the drain close callback registration. Dropped on destruction to unregister.
  Envoy::Common::CallbackHandlePtr drain_handle_;

  // Handle for the shutdown lifecycle callback registration.
  Server::ServerLifecycleNotifier::HandlePtr shutdown_handle_;

  // Handle for the server initialized lifecycle callback registration.
  Server::ServerLifecycleNotifier::HandlePtr server_initialized_handle_;

  // Thread-local slot backing both the worker fan-out and the worker_slot_set/get pattern.
  ThreadLocal::TypedSlotPtr<WorkerSlotData> worker_slot_;
  // The worker events that on_cluster_new requested, posted once it returns.
  std::vector<uint64_t> worker_event_ids_from_on_cluster_new_;

  // HTTP callout tracking.
  uint64_t next_callout_id_ = 1; // 0 is reserved as an invalid id.
  absl::flat_hash_map<uint64_t, std::unique_ptr<HttpCalloutCallback>> http_callouts_;

  // Whether on_cluster_init has returned.
  bool on_cluster_init_returned_ = false;
  // Whether the module called pre_init_complete before on_cluster_init returned.
  bool pre_init_complete_pending_ = false;
  // Set once the cluster manager released this cluster.
  bool released_ = false;
};

/**
 * This class is used to schedule a cluster event hook from a different thread than the main thread.
 * This is created via envoy_dynamic_module_callback_cluster_scheduler_new and deleted via
 * envoy_dynamic_module_callback_cluster_scheduler_delete.
 */
class DynamicModuleClusterScheduler {
public:
  /**
   * Creates a new scheduler for the given cluster.
   */
  static DynamicModuleClusterScheduler* create(DynamicModuleCluster* cluster) {
    return new DynamicModuleClusterScheduler(cluster->weak_from_this());
  }

  void commit(uint64_t event_id) {
    // Lock the cluster so its dispatcher member stays valid across `post`.
    auto cluster_shared = cluster_.lock();
    if (!cluster_shared) {
      return;
    }
    cluster_shared->dispatcher_.post([cluster = cluster_, event_id]() {
      if (std::shared_ptr<DynamicModuleCluster> cs = cluster.lock()) {
        cs->onScheduled(event_id);
      }
    });
  }

private:
  explicit DynamicModuleClusterScheduler(std::weak_ptr<DynamicModuleCluster> cluster)
      : cluster_(std::move(cluster)) {}

  // Using a weak pointer to avoid unnecessarily extending the lifetime of the cluster.
  std::weak_ptr<DynamicModuleCluster> cluster_;
};

/**
 * Wraps an Envoy timer owned by a DynamicModuleLoadBalancer (per-worker). It is created via
 * envoy_dynamic_module_callback_cluster_worker_timer_new and deleted via
 * envoy_dynamic_module_callback_cluster_worker_timer_delete.
 *
 * The timer, its fired callback, and its deletion are all confined to the worker thread that
 * created it, so no cross-thread synchronization is needed.
 */
class DynamicModuleClusterWorkerTimer {
public:
  // Separated from construction so the timer callback can capture a stable pointer to this object.
  void setTimer(Event::TimerPtr timer) { timer_ = std::move(timer); }
  Event::Timer& timer() { return *timer_; }

private:
  Event::TimerPtr timer_;
};

/**
 * Registry of the async host selections that are in flight for one load balancer, keyed by the
 * LoadBalancerContext pointer that the module echoes back on completion.
 *
 * A load balancer serves many concurrent async selections, so the cancellation state cannot live
 * in a single slot on the load balancer. It is keyed per selection here instead.
 *
 * The registry is shared between the load balancer and every `cancelable` it hands to the router,
 * because the router may destroy one after the load balancer is gone. It is mutex guarded because a
 * module may complete a selection from any thread while the owning worker thread starts new ones.
 */
class DynamicModuleAsyncHostSelectionRegistry {
public:
  // `dispatcher` belongs to the load balancer's thread. The registry holds no reference to the
  // cluster, its handle or its config, since a module thread can hold it for a whole completion
  // call. A `cancelable` pins only the config.
  explicit DynamicModuleAsyncHostSelectionRegistry(Event::Dispatcher& dispatcher)
      : dispatcher_(&dispatcher) {}

  /**
   * Records a new in-flight selection. The caller keeps a copy of `cancelled` in the `cancelable`
   * it returns to the router, so cancellation state outlives this entry.
   */
  void add(envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context,
           const std::shared_ptr<std::atomic<bool>>& cancelled) {
    absl::MutexLock lock(&mutex_);
    entries_[context] = cancelled;
  }

  /** Drops the entry for `context`. Safe to call for a context that was never added. */
  void remove(envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context) {
    absl::MutexLock lock(&mutex_);
    entries_.erase(context);
  }

  /**
   * Returns the cancellation flag for `context`, or nullptr when no selection is in flight for it.
   * A nullptr result means the selection was already completed or cancelled, so the caller must
   * drop the event rather than touch the context.
   */
  std::shared_ptr<std::atomic<bool>>
  find(envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context) const {
    absl::MutexLock lock(&mutex_);
    auto it = entries_.find(context);
    return it == entries_.end() ? nullptr : it->second;
  }

  /**
   * Posts `callback` to the load balancer's thread, or drops it once the load balancer is gone,
   * since that thread may destroy its dispatcher next.
   */
  void postToLoadBalancerThread(Event::PostCb callback) {
    absl::MutexLock lock(&dispatcher_mutex_);
    if (dispatcher_ != nullptr) {
      dispatcher_->post(std::move(callback));
    }
  }

  /**
   * Called by the load balancer's destructor. Posts a no-host result for every selection still in
   * flight, so its stream fails instead of waiting for a timeout, then stops posting to the thread.
   */
  void onLoadBalancerDestroyed() {
    std::vector<std::pair<envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
                          std::shared_ptr<std::atomic<bool>>>>
        in_flight;
    {
      absl::MutexLock lock(&mutex_);
      in_flight.assign(entries_.begin(), entries_.end());
    }
    absl::MutexLock lock(&dispatcher_mutex_);
    for (auto& [context, cancelled] : in_flight) {
      // Posted rather than called inline, so the router never runs inside load balancer teardown.
      dispatcher_->post([context, cancelled = std::move(cancelled)]() {
        // A selection the router cancelled or the module completed first is not touched.
        if (cancelled->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        static_cast<Upstream::LoadBalancerContext*>(context)->onAsyncHostSelection(
            nullptr, "load_balancer_destroyed");
      });
    }
    dispatcher_ = nullptr;
    load_balancer_live_.store(false, std::memory_order_release);
  }

  /**
   * True while `context` maps to the selection whose flag is `cancelled`, so a selection that
   * started on the same context later is told apart.
   */
  bool inFlight(envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context,
                const std::atomic<bool>* cancelled) const {
    absl::MutexLock lock(&mutex_);
    auto it = entries_.find(context);
    return it != entries_.end() && it->second.get() == cancelled;
  }

  /**
   * True until the load balancer that owns this registry is destroyed. Read on that load balancer's
   * thread, where its destruction runs, true means the load balancer stays alive for the rest of
   * the current callback. Lock free, so a post never waits behind a module thread's post.
   */
  bool loadBalancerLive() const { return load_balancer_live_.load(std::memory_order_acquire); }

  /** Number of in-flight selections. */
  size_t sizeForTest() const {
    absl::MutexLock lock(&mutex_);
    return entries_.size();
  }

private:
  // Separate from `mutex_`, so the entry updates every chooseHost makes never wait behind a post.
  absl::Mutex dispatcher_mutex_;
  Event::Dispatcher* dispatcher_ ABSL_GUARDED_BY(dispatcher_mutex_);
  std::atomic<bool> load_balancer_live_{true};
  mutable absl::Mutex mutex_;
  absl::flat_hash_map<envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
                      std::shared_ptr<std::atomic<bool>>>
      entries_ ABSL_GUARDED_BY(mutex_);
};

using DynamicModuleAsyncHostSelectionRegistrySharedPtr =
    std::shared_ptr<DynamicModuleAsyncHostSelectionRegistry>;

/**
 * Async host selection handle that bridges the dynamic module's async host selection to Envoy's
 * LoadBalancerContext::onAsyncHostSelection. This is created when the module returns an async
 * pending result from choose_host, and destroyed after Envoy delivers the result or the selection
 * is canceled.
 */
class DynamicModuleAsyncHostSelectionHandle : public Upstream::AsyncHostSelectionHandle {
public:
  // `config` supplies the module's cancel hook. `registry` and `context` drop this selection's
  // entry on destruction. Each may be null or unset in unit tests that exercise cancellation
  // without a module or a registry.
  DynamicModuleAsyncHostSelectionHandle(
      envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr async_handle,
      envoy_dynamic_module_type_cluster_lb_module_ptr in_module_lb,
      DynamicModuleClusterConfigSharedPtr config, std::shared_ptr<std::atomic<bool>> cancelled,
      DynamicModuleAsyncHostSelectionRegistrySharedPtr registry = nullptr,
      envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context = nullptr)
      : async_handle_(async_handle), in_module_lb_(in_module_lb), config_(std::move(config)),
        cancelled_(std::move(cancelled)), registry_(std::move(registry)), context_(context) {}

  ~DynamicModuleAsyncHostSelectionHandle() override;

  void cancel() override;

private:
  envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr async_handle_;
  envoy_dynamic_module_type_cluster_lb_module_ptr in_module_lb_{nullptr};
  // Owns the module, so the cancel hook this handle calls on destruction never runs after the
  // module is unloaded, even when the router keeps the handle past a cluster removal.
  DynamicModuleClusterConfigSharedPtr config_;
  // Per-selection cancellation flag. The completion path reads the same object through the
  // registry, so setting it here is observed there. The router may destroy this handle right after
  // cancel(), which is why the flag is shared rather than owned.
  std::shared_ptr<std::atomic<bool>> cancelled_;
  // Shared so a handle outliving its load balancer can still drop its entry.
  DynamicModuleAsyncHostSelectionRegistrySharedPtr registry_;
  envoy_dynamic_module_type_cluster_lb_context_envoy_ptr context_{nullptr};
};

/**
 * Bounds the lifetime of the filter state views returned by the cluster load balancer callbacks.
 * The serialized values are cleared when the outermost host selection callback returns so a module
 * can hold several views during a single callback. The backing storage lives in abi_impl.cc.
 */
class ClusterLbFilterStateScratchGuard {
public:
  ClusterLbFilterStateScratchGuard();
  ~ClusterLbFilterStateScratchGuard();
  ClusterLbFilterStateScratchGuard(const ClusterLbFilterStateScratchGuard&) = delete;
  ClusterLbFilterStateScratchGuard& operator=(const ClusterLbFilterStateScratchGuard&) = delete;
};

// Returns the number of retained cluster load balancer filter state values on this thread. Test
// only.
size_t clusterLbFilterStateScratchSizeForTest();

/**
 * Load balancer that delegates to the dynamic module.
 */
class DynamicModuleLoadBalancer : public Upstream::LoadBalancer {
public:
  // ``priority_set`` must be the worker local priority set supplied via
  // ``LoadBalancerParams::priority_set``. The membership update subscription is registered on it so
  // that the callback list is mutated only on the thread that owns this load balancer instance.
  DynamicModuleLoadBalancer(const DynamicModuleClusterHandleSharedPtr& handle,
                            const Upstream::PrioritySet& priority_set);
  ~DynamicModuleLoadBalancer() override;

  // Upstream::LoadBalancer.
  Upstream::HostSelectionResponse chooseHost(Upstream::LoadBalancerContext* context) override;
  Upstream::HostConstSharedPtr peekAnotherHost(Upstream::LoadBalancerContext*) override {
    return nullptr;
  }
  std::optional<Upstream::SelectedPoolAndConnection>
  selectExistingConnection(Upstream::LoadBalancerContext*, const Upstream::Host&,
                           std::vector<uint8_t>&) override {
    return std::nullopt;
  }
  OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetimeCallbacks() override {
    return {};
  }

  // Worker local priority set used to answer host queries from the lb callbacks.
  const Upstream::PrioritySet& prioritySet() const;

  // Access the handle for async host selection completion.
  const DynamicModuleClusterHandleSharedPtr& handle() const { return handle_; }

  /**
   * Returns the registry of in-flight async host selections. The async completion callback in
   * abi_impl.cc looks the completing selection up by its LoadBalancerContext pointer, so a
   * cancellation on one selection cannot suppress the completion of another.
   */
  const DynamicModuleAsyncHostSelectionRegistrySharedPtr& asyncSelections() const {
    return async_selections_;
  }

  /**
   * Returns the worker thread's dispatcher captured during a chooseHost with a downstream
   * connection, or nullptr if no such chooseHost has run on this worker yet. Used by the worker
   * timer ABI callbacks to create timers on the correct dispatcher. Sticky and atomic, so a read
   * from another thread is not a data race.
   */
  Event::Dispatcher* workerDispatcher() const {
    return worker_dispatcher_.load(std::memory_order_acquire);
  }

  // The cluster config holding the resolved module function pointers.
  const DynamicModuleClusterConfigSharedPtr& config() const { return handle_->cluster()->config(); }

  // The in-module load balancer pointer passed to module hooks.
  envoy_dynamic_module_type_cluster_lb_module_ptr inModuleLb() const { return in_module_lb_; }

  // Per-host custom data storage.
  bool setHostData(uint32_t priority, size_t index, uintptr_t data);
  bool getHostData(uint32_t priority, size_t index, uintptr_t* data) const;

  // Accessors for hosts added/removed during the on_host_membership_update callback.
  const Upstream::HostVector* hostsAdded() const { return hosts_added_; }
  const Upstream::HostVector* hostsRemoved() const { return hosts_removed_; }

  // Hosts whose health changed since the previous update this worker applied, or nullptr outside
  // the callback or when unknown (a priority without persistent partitions, or a health refresh).
  const Upstream::HostVector* healthChangedHosts();

  // Returns the priority set that this load balancer subscribes to for host membership updates.
  const Upstream::PrioritySet& memberUpdatePrioritySet() const { return priority_set_; }

  /**
   * Looks up `lb` in the process-wide registry of live instances. Returns true and invokes `f`
   * with the instance under the registry lock when found, false otherwise. Used by the async
   * host selection completion ABI callback, which receives a raw pointer from the module that
   * may outlive the load balancer.
   */
  static bool withActiveInstance(const DynamicModuleLoadBalancer* lb,
                                 absl::FunctionRef<void(const DynamicModuleLoadBalancer&)> f);

private:
  // Drops the per-host data of the hosts a membership update removed.
  void dropRemovedHostData(const Upstream::HostVector& hosts_removed);

  const DynamicModuleClusterHandleSharedPtr handle_;
  // Worker local priority set that backs the membership update subscription and answers host
  // queries from the lb callbacks.
  const Upstream::PrioritySet& priority_set_;
  envoy_dynamic_module_type_cluster_lb_module_ptr in_module_lb_;

  // In-flight async host selections keyed by LoadBalancerContext pointer. Shared with every
  // `cancelable` handed to the router so one outliving this load balancer stays safe. It posts each
  // result to the thread that built this load balancer, which every chooseHost runs on.
  const DynamicModuleAsyncHostSelectionRegistrySharedPtr async_selections_;

  // Worker thread dispatcher captured during chooseHost, used to create worker timers. Sticky: once
  // captured it is never cleared, since the worker dispatcher is stable for the worker's life.
  // Atomic so a read from another thread is not a data race.
  std::atomic<Event::Dispatcher*> worker_dispatcher_{nullptr};

  // Per-host data storage keyed by the host, so a value stays with its host when a membership
  // update moves the host to another index. The member update callback drops the values of removed
  // hosts, so a host allocated later at the same memory address starts with none. This is
  // per-LB-instance (per-worker).
  absl::flat_hash_map<const Upstream::Host*, uintptr_t> per_host_data_;

  // Temporary pointers to host vectors, valid only during on_host_membership_update callback.
  const Upstream::HostVector* hosts_added_{};
  const Upstream::HostVector* hosts_removed_{};

  // Membership update callback handle.
  Envoy::Common::CallbackHandlePtr member_update_cb_;
  // Records the priorities each membership update touched, which fire before the member callback.
  Envoy::Common::CallbackHandlePtr priority_update_cb_;
  std::vector<uint32_t> updated_priorities_;
  // Built on the first healthChangedHosts() call of a membership update callback.
  std::optional<Upstream::HostVector> health_changed_hosts_;
  bool health_changed_hosts_known_{false};

  friend class DynamicModuleClusterTestPeer;
};

/**
 * Factory for creating DynamicModuleCluster instances.
 */
class DynamicModuleClusterFactory
    : public Upstream::ConfigurableClusterFactoryBase<
          envoy::extensions::clusters::dynamic_modules::v3::ClusterConfig> {
public:
  DynamicModuleClusterFactory()
      : ConfigurableClusterFactoryBase("envoy.clusters.dynamic_modules") {}

private:
  friend class DynamicModuleClusterFactoryTestPeer;
  absl::StatusOr<
      std::pair<Upstream::ClusterImplBaseSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
  createClusterWithConfig(
      const envoy::config::cluster::v3::Cluster& cluster,
      const envoy::extensions::clusters::dynamic_modules::v3::ClusterConfig& proto_config,
      Upstream::ClusterFactoryContext& context) override;
};

DECLARE_FACTORY(DynamicModuleClusterFactory);

} // namespace DynamicModules
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy
