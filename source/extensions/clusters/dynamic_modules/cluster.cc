#include "source/extensions/clusters/dynamic_modules/cluster.h"

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/local_info/local_info.h"
#include "envoy/network/connection.h"
#include "envoy/network/drain_decision.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/thread.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/dynamic_modules/persistent_host_set.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicModules {

namespace {

/**
 * Thread-aware load balancer that creates DynamicModuleLoadBalancer instances per worker.
 */
struct DynamicModuleThreadAwareLoadBalancer : public Upstream::ThreadAwareLoadBalancer {
  DynamicModuleThreadAwareLoadBalancer(DynamicModuleClusterHandleSharedPtr handle)
      : handle_(std::move(handle)) {}

  struct LoadBalancerFactory : public Upstream::LoadBalancerFactory {
    LoadBalancerFactory(DynamicModuleClusterHandleSharedPtr handle) : handle_(std::move(handle)) {}

    Upstream::LoadBalancerPtr create(Upstream::LoadBalancerParams params) override {
      return std::make_unique<DynamicModuleLoadBalancer>(handle_, params.priority_set);
    }
    bool recreateOnHostChangeDeprecated() const override { return false; }

    DynamicModuleClusterHandleSharedPtr handle_;
  };

  Upstream::LoadBalancerFactorySharedPtr factory() override {
    return std::make_shared<LoadBalancerFactory>(handle_);
  }

  absl::Status initialize() override { return absl::OkStatus(); }

  DynamicModuleClusterHandleSharedPtr handle_;
};

/**
 * Runs a cleanup when the main dispatcher destroys it on the main thread. Unlike posted callbacks,
 * the dispatcher also destroys these when it shuts down.
 */
class MainThreadCleanup : public Event::DispatcherThreadDeletable, public Cleanup {
public:
  using Cleanup::Cleanup;
};

} // namespace

// =================================================================================================
// DynamicModuleClusterConfig
// =================================================================================================

absl::StatusOr<std::shared_ptr<DynamicModuleClusterConfig>> DynamicModuleClusterConfig::create(
    const std::string& cluster_name, const std::string& cluster_config,
    Envoy::Extensions::DynamicModules::DynamicModulePtr module, Stats::Scope& stats_scope,
    bool persistent_host_partitions_allowed, Event::Dispatcher& main_thread_dispatcher) {
  // A worker slot payload or a pending async host selection can release the last reference on a
  // worker, after the cluster is gone. The config's destroy hook and the module's unload then run
  // on the main thread, where the config was created. The main dispatcher outlives every config,
  // since the server stops its workers and destroys its cluster manager before the dispatcher.
  auto config = std::shared_ptr<DynamicModuleClusterConfig>(
      new DynamicModuleClusterConfig(cluster_name, cluster_config, std::move(module), stats_scope,
                                     persistent_host_partitions_allowed),
      [&main_thread_dispatcher](DynamicModuleClusterConfig* config) {
        if (Thread::MainThread::isMainOrTestThread()) {
          delete config;
          return;
        }
        main_thread_dispatcher.deleteInDispatcherThread(
            std::make_unique<MainThreadCleanup>([config]() { delete config; }));
      });

  // Resolve all required function pointers from the dynamic module.
#define RESOLVE_SYMBOL(name, type, member)                                                         \
  {                                                                                                \
    auto symbol_or_error = config->dynamic_module_->getFunctionPointer<type>(name);                \
    if (!symbol_or_error.ok()) {                                                                   \
      return symbol_or_error.status();                                                             \
    }                                                                                              \
    config->member = symbol_or_error.value();                                                      \
  }

  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_config_new", OnClusterConfigNewType,
                 on_cluster_config_new_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_config_destroy", OnClusterConfigDestroyType,
                 on_cluster_config_destroy_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_new", OnClusterNewType, on_cluster_new_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_init", OnClusterInitType, on_cluster_init_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_destroy", OnClusterDestroyType,
                 on_cluster_destroy_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_lb_new", OnClusterLbNewType, on_cluster_lb_new_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_lb_destroy", OnClusterLbDestroyType,
                 on_cluster_lb_destroy_);
  RESOLVE_SYMBOL("envoy_dynamic_module_on_cluster_lb_choose_host", OnClusterLbChooseHostType,
                 on_cluster_lb_choose_host_);

#undef RESOLVE_SYMBOL

  // Optional hooks. Modules that don't need async host selection or scheduling don't need to
  // implement these.
  auto on_cancel = config->dynamic_module_->getFunctionPointer<OnClusterLbCancelHostSelectionType>(
      "envoy_dynamic_module_on_cluster_lb_cancel_host_selection");
  config->on_cluster_lb_cancel_host_selection_ = on_cancel.ok() ? on_cancel.value() : nullptr;

  auto on_scheduled = config->dynamic_module_->getFunctionPointer<OnClusterScheduledType>(
      "envoy_dynamic_module_on_cluster_scheduled");
  config->on_cluster_scheduled_ = on_scheduled.ok() ? on_scheduled.value() : nullptr;

  auto on_worker_event = config->dynamic_module_->getFunctionPointer<OnClusterWorkerEventType>(
      "envoy_dynamic_module_on_cluster_worker_event");
  config->on_cluster_worker_event_ = on_worker_event.ok() ? on_worker_event.value() : nullptr;

  auto on_worker_slot_destroy =
      config->dynamic_module_->getFunctionPointer<OnClusterWorkerSlotDataDestroyType>(
          "envoy_dynamic_module_on_cluster_worker_slot_data_destroy");
  config->on_cluster_worker_slot_data_destroy_ =
      on_worker_slot_destroy.ok() ? on_worker_slot_destroy.value() : nullptr;

  // Lifecycle hooks are optional. Modules that don't need them don't need to implement them.
  auto on_server_initialized =
      config->dynamic_module_->getFunctionPointer<OnClusterServerInitializedType>(
          "envoy_dynamic_module_on_cluster_server_initialized");
  config->on_cluster_server_initialized_ =
      on_server_initialized.ok() ? on_server_initialized.value() : nullptr;

  auto on_drain_started = config->dynamic_module_->getFunctionPointer<OnClusterDrainStartedType>(
      "envoy_dynamic_module_on_cluster_drain_started");
  config->on_cluster_drain_started_ = on_drain_started.ok() ? on_drain_started.value() : nullptr;

  auto on_shutdown = config->dynamic_module_->getFunctionPointer<OnClusterShutdownType>(
      "envoy_dynamic_module_on_cluster_shutdown");
  config->on_cluster_shutdown_ = on_shutdown.ok() ? on_shutdown.value() : nullptr;

  auto on_http_callout_done =
      config->dynamic_module_->getFunctionPointer<OnClusterHttpCalloutDoneType>(
          "envoy_dynamic_module_on_cluster_http_callout_done");
  config->on_cluster_http_callout_done_ =
      on_http_callout_done.ok() ? on_http_callout_done.value() : nullptr;

  auto on_lb_membership_update =
      config->dynamic_module_->getFunctionPointer<OnClusterLbOnHostMembershipUpdateType>(
          "envoy_dynamic_module_on_cluster_lb_on_host_membership_update");
  config->on_cluster_lb_on_host_membership_update_ =
      on_lb_membership_update.ok() ? on_lb_membership_update.value() : nullptr;

  auto on_worker_timer_fired =
      config->dynamic_module_->getFunctionPointer<OnClusterWorkerTimerFiredType>(
          "envoy_dynamic_module_on_cluster_worker_timer_fired");
  config->on_cluster_worker_timer_fired_ =
      on_worker_timer_fired.ok() ? on_worker_timer_fired.value() : nullptr;

  auto on_lb_resume =
      config->dynamic_module_->getFunctionPointer<OnClusterLbResumeHostSelectionType>(
          "envoy_dynamic_module_on_cluster_lb_resume_host_selection");
  config->on_cluster_lb_resume_host_selection_ = on_lb_resume.ok() ? on_lb_resume.value() : nullptr;

  // Call on_cluster_config_new to get the in-module configuration.
  envoy_dynamic_module_type_envoy_buffer name_buffer = {config->cluster_name_.data(),
                                                        config->cluster_name_.size()};
  envoy_dynamic_module_type_envoy_buffer config_buffer = {config->cluster_config_.data(),
                                                          config->cluster_config_.size()};

  config->in_module_config_ =
      config->on_cluster_config_new_(config.get(), name_buffer, config_buffer);
  if (config->in_module_config_ == nullptr) {
    return absl::InvalidArgumentError("Failed to create in-module cluster configuration");
  }

  config->stat_creation_frozen_ = true;

  return config;
}

DynamicModuleClusterConfig::DynamicModuleClusterConfig(
    const std::string& cluster_name, const std::string& cluster_config,
    Envoy::Extensions::DynamicModules::DynamicModulePtr module, Stats::Scope& stats_scope,
    bool persistent_host_partitions_allowed)
    : persistent_host_partitions_allowed_(persistent_host_partitions_allowed),
      stats_scope_(stats_scope.createScope("dynamicmodulescustom.")), metrics_(*stats_scope_),
      cluster_name_(cluster_name), cluster_config_(cluster_config),
      dynamic_module_(std::move(module)) {}

DynamicModuleClusterConfig::~DynamicModuleClusterConfig() {
  if (in_module_config_ != nullptr && on_cluster_config_destroy_ != nullptr) {
    on_cluster_config_destroy_(in_module_config_);
  }
}

// =================================================================================================
// DynamicModuleClusterHandle
// =================================================================================================

DynamicModuleClusterHandle::~DynamicModuleClusterHandle() {
  std::shared_ptr<DynamicModuleCluster> cluster = std::move(cluster_);
  cluster_.reset();
  if (cluster == nullptr) {
    return;
  }
  Event::Dispatcher& dispatcher = cluster->dispatcher_;
  // The lifecycle handle resets unregister from main-thread-owned notifiers. When the handle is
  // destroyed on a worker thread, defer the full teardown to the main dispatcher.
  if (!Thread::MainThread::isMainOrTestThread()) {
    dispatcher.deleteInDispatcherThread(
        std::make_unique<MainThreadCleanup>([cluster = std::move(cluster)]() mutable {
          cluster->server_initialized_handle_.reset();
          cluster->shutdown_handle_.reset();
          cluster->drain_handle_.reset();
          cluster.reset();
        }));
    return;
  }
  cluster->server_initialized_handle_.reset();
  cluster->shutdown_handle_.reset();
  cluster->drain_handle_.reset();
  dispatcher.deleteInDispatcherThread(std::make_unique<MainThreadCleanup>(
      [cluster = std::move(cluster)]() mutable { cluster.reset(); }));
}

// =================================================================================================
// DynamicModuleCluster
// =================================================================================================

DynamicModuleCluster::DynamicModuleCluster(const envoy::config::cluster::v3::Cluster& cluster,
                                           DynamicModuleClusterConfigSharedPtr config,
                                           Upstream::ClusterFactoryContext& context,
                                           absl::Status& creation_status)
    : ClusterImplBase(cluster, context, creation_status,
                      config->use_persistent_host_partitions_ ? &PersistentHostSet::create
                                                              : nullptr),
      config_(std::move(config)),
      dispatcher_(context.serverFactoryContext().mainThreadDispatcher()),
      server_context_(context.serverFactoryContext()) {}

absl::Status DynamicModuleCluster::initializeInModuleCluster() {
  // Create the in-module cluster instance.
  in_module_cluster_ = config_->on_cluster_new_(config_->in_module_config_, this);
  if (in_module_cluster_ == nullptr) {
    return absl::InvalidArgumentError("Failed to create in-module cluster instance");
  }

  // Initialize the priority set with an empty host set at priority 0.
  priority_set_.getOrCreateHostSet(0);
  // Allocate and seed the worker slot before worker threads can observe this cluster.
  ensureWorkerSlot();
  for (const uint64_t event_id : worker_event_ids_from_on_cluster_new_) {
    runOnAllWorkers(event_id);
  }
  worker_event_ids_from_on_cluster_new_.clear();

  registerLifecycleCallbacks();
  return absl::OkStatus();
}

DynamicModuleCluster::~DynamicModuleCluster() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (in_module_cluster_ != nullptr && config_->on_cluster_destroy_ != nullptr) {
    config_->on_cluster_destroy_(in_module_cluster_);
  }

  // Cancel any pending HTTP callouts before destroying the cluster, including the ones that the
  // destroy hook started.
  for (auto& callout : http_callouts_) {
    if (callout.second->request_ != nullptr) {
      callout.second->request_->cancel();
    }
  }
  http_callouts_.clear();
}

void DynamicModuleCluster::registerLifecycleCallbacks() {
  if (config_->on_cluster_server_initialized_ != nullptr) {
    server_initialized_handle_ = server_context_.lifecycleNotifier().registerCallback(
        Server::ServerLifecycleNotifier::Stage::PostInit, [this]() {
          if (in_module_cluster_ != nullptr) {
            ENVOY_LOG(debug, "dynamic module cluster server initialized");
            config_->on_cluster_server_initialized_(this, in_module_cluster_);
          }
        });
  }

  if (config_->on_cluster_drain_started_ != nullptr) {
    drain_handle_ = server_context_.drainManager().addOnDrainCloseCb(
        Network::DrainDirection::All, [this](std::chrono::milliseconds) -> absl::Status {
          if (in_module_cluster_ != nullptr) {
            ENVOY_LOG(debug, "dynamic module cluster drain started");
            config_->on_cluster_drain_started_(this, in_module_cluster_);
          }
          return absl::OkStatus();
        });
  }

  if (config_->on_cluster_shutdown_ != nullptr) {
    shutdown_handle_ = server_context_.lifecycleNotifier().registerCallback(
        Server::ServerLifecycleNotifier::Stage::ShutdownExit, [this](Event::PostCb completion_cb) {
          if (in_module_cluster_ != nullptr) {
            ENVOY_LOG(debug, "dynamic module cluster shutdown started");
            auto* completion = new Event::PostCb(std::move(completion_cb));
            config_->on_cluster_shutdown_(
                this, in_module_cluster_,
                [](void* context) {
                  auto* cb = static_cast<Event::PostCb*>(context);
                  (*cb)();
                  delete cb;
                },
                static_cast<void*>(completion));
          } else {
            completion_cb();
          }
        });
  }
}

void DynamicModuleCluster::reloadHealthyHostsHelper(const Upstream::HostSharedPtr& host) {
  if (!usesPersistentHostSets()) {
    ClusterImplBase::reloadHealthyHostsHelper(host);
    return;
  }
  // Re-partition inside the persistent host sets so they keep handing workers snapshots. A null
  // host comes from finishInitialization() with a health checker; a host the cluster no longer
  // holds needs no update.
  if (host != nullptr) {
    applyPersistentHealthChange(host);
    return;
  }
  for (uint32_t priority = 0; priority < priority_set_.hostSetsPerPriority().size(); ++priority) {
    updateHostsFromSnapshot(priority, persistentHostSet(priority).refreshHealth(), {}, {});
  }
}

bool DynamicModuleCluster::usesPersistentHostSets() const {
  return priority_set_.hostSetFactory() == &PersistentHostSet::create;
}

OptRef<const envoy::config::core::v3::Locality> DynamicModuleCluster::localLocality() const {
  const auto& node = server_context_.localInfo().node();
  if (!node.has_locality()) {
    return {};
  }
  return node.locality();
}

PersistentHostSet& DynamicModuleCluster::persistentHostSet(uint32_t priority) {
  ASSERT(usesPersistentHostSets());
  priority_set_.getOrCreateHostSet(priority);
  auto& host_set = static_cast<PersistentHostSet&>(*priority_set_.hostSetsPerPriority()[priority]);
  host_set.setLocalLocality(localLocality());
  return host_set;
}

void DynamicModuleCluster::updateHostsFromSnapshot(uint32_t priority,
                                                   Upstream::HostSetSnapshotConstSharedPtr snapshot,
                                                   const Upstream::HostVector& hosts_added,
                                                   const Upstream::HostVector& hosts_removed) {
  priority_set_.updateHosts(priority,
                            Upstream::HostSetImpl::snapshotUpdateHostsParams(std::move(snapshot)),
                            priority_set_.hostSetsPerPriority()[priority]->localityWeights(),
                            hosts_added, hosts_removed, std::nullopt, std::nullopt);
}

bool DynamicModuleCluster::applyPersistentHealthChange(const Upstream::HostSharedPtr& host) {
  // Hosts keep the priority they were added at.
  if (!usesPersistentHostSets() || host->priority() >= priority_set_.hostSetsPerPriority().size()) {
    return false;
  }
  auto snapshot = persistentHostSet(host->priority()).applyHostHealthChange(host);
  if (snapshot == nullptr) {
    return false;
  }
  updateHostsFromSnapshot(host->priority(), std::move(snapshot), {}, {});
  return true;
}

void DynamicModuleCluster::initialize(std::function<absl::Status()> callback) {
  // The callback refers to cluster manager state for this cluster, which is gone once the cluster
  // manager released the cluster. Health checks can still finish the initialization after that.
  ClusterImplBase::initialize([this, callback = std::move(callback)]() -> absl::Status {
    return released_ || callback == nullptr ? absl::OkStatus() : callback();
  });
}

void DynamicModuleCluster::startPreInit() {
  // Call the module's init function. The module is expected to call
  // envoy_dynamic_module_callback_cluster_pre_init_complete when ready.
  config_->on_cluster_init_(this, in_module_cluster_);
  on_cluster_init_returned_ = true;
  if (pre_init_complete_pending_) {
    completePreInit();
  }
}

void DynamicModuleCluster::preInitComplete() {
  // Completing before on_cluster_init returns would create the load balancer while the module is
  // still running.
  if (!on_cluster_init_returned_) {
    pre_init_complete_pending_ = true;
    return;
  }
  // Completing in place can free the cluster that this one replaces while Envoy runs a callback
  // list that holds it, such as the lifecycle or drain callbacks.
  dispatcher_.post([weak_cluster = weak_from_this()]() {
    if (std::shared_ptr<DynamicModuleCluster> cluster = weak_cluster.lock()) {
      cluster->completePreInit();
    }
  });
}

void DynamicModuleCluster::completePreInit() {
  // A released cluster must not start its health checks.
  if (!released_) {
    onPreInitComplete();
  }
}

void DynamicModuleCluster::usePersistentHostMap() {
  priority_set_.usePersistentCrossPriorityHostMap();
}

void DynamicModuleCluster::onScheduled(uint64_t event_id) {
  if (in_module_cluster_ != nullptr && config_->on_cluster_scheduled_ != nullptr) {
    config_->on_cluster_scheduled_(this, in_module_cluster_, event_id);
  }
}

void DynamicModuleCluster::ensureWorkerSlot() {
  ASSERT(dispatcher_.isThreadSafe(),
         "DynamicModuleCluster::ensureWorkerSlot must be called from the main thread");
  if (worker_slot_ == nullptr) {
    worker_slot_ =
        ThreadLocal::TypedSlot<WorkerSlotData>::makeUnique(server_context_.threadLocal());
    // Seed with a null-payload factory so the slot is in a "set" state before any payload is
    // published.
    worker_slot_->set(
        [](Event::Dispatcher&) -> std::shared_ptr<WorkerSlotData> { return nullptr; });
  }
}

void DynamicModuleCluster::runOnAllWorkers(uint64_t event_id) {
  ASSERT(dispatcher_.isThreadSafe(),
         "envoy_dynamic_module_callback_cluster_run_on_all_workers must be called from the main "
         "thread");
  if (config_->on_cluster_worker_event_ == nullptr) {
    // If the module did not export envoy_dynamic_module_on_cluster_worker_event, this call is a
    // no-op: no slot allocation and no fan-out.
    return;
  }
  // The workers are gone once thread local storage shut down, for example when a cluster is
  // destroyed at exit.
  if (server_context_.threadLocal().isShutdown()) {
    return;
  }
  // The workers read in_module_cluster_, which is set once on_cluster_new returns.
  if (in_module_cluster_ == nullptr) {
    worker_event_ids_from_on_cluster_new_.push_back(event_id);
    return;
  }

  ensureWorkerSlot();

  // weak_from_this lets workers racing cluster destruction skip safely. The lambda also filters
  // out the main thread because Envoy's TLS engine fires runOnAllThreads on main too.
  auto weak_self = weak_from_this();
  worker_slot_->runOnAllThreads([weak_self, event_id](OptRef<WorkerSlotData>) {
    if (Thread::MainThread::isMainOrTestThread()) {
      return;
    }
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    if (self->in_module_cluster_ != nullptr && self->config_->on_cluster_worker_event_ != nullptr) {
      self->config_->on_cluster_worker_event_(self.get(), self->in_module_cluster_, event_id);
    }
  });
}

void DynamicModuleCluster::workerSlotSet(
    envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr data_ptr) {
  ASSERT(dispatcher_.isThreadSafe(),
         "envoy_dynamic_module_callback_cluster_worker_slot_set must be called from the main "
         "thread");
  // Capture the wrapper by value so every thread observes the same shared_ptr (single-pointer
  // semantics); the prior wrapper is released when its last reference drops, firing the module's
  // destroy hook.
  auto wrapper = std::make_shared<WorkerSlotData>(
      data_ptr, config_->on_cluster_worker_slot_data_destroy_, config_);
  // The workers are gone once thread local storage shut down, so the wrapper releases the data.
  if (server_context_.threadLocal().isShutdown()) {
    return;
  }
  ensureWorkerSlot();
  worker_slot_->set(
      [wrapper](Event::Dispatcher&) -> std::shared_ptr<WorkerSlotData> { return wrapper; });
}

envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr
DynamicModuleCluster::workerSlotGet() {
  // Guard against access from threads with no TLS registration: TypedSlot::get on such a thread
  // would index past the slot vector.
  if (worker_slot_ == nullptr || !worker_slot_->currentThreadRegistered()) {
    return nullptr;
  }
  OptRef<WorkerSlotData> ref = worker_slot_->get();
  if (!ref.has_value()) {
    return nullptr;
  }
  return ref->data();
}

namespace {
// Builds hosts-per-locality from a host vector using value-based locality comparison.
Upstream::HostsPerLocalityConstSharedPtr
buildHostsPerLocality(const Upstream::HostVector& hosts,
                      OptRef<const envoy::config::core::v3::Locality> local_locality) {
  LocalityMap<Upstream::HostVector> per_locality_hosts;
  for (const auto& host : hosts) {
    per_locality_hosts[host->locality()].push_back(host);
  }
  std::vector<Upstream::HostVector> locality_hosts;
  locality_hosts.reserve(per_locality_hosts.size());
  const bool has_local_locality = forEachLocalityLocalFirst(
      per_locality_hosts, local_locality, [&locality_hosts](Upstream::HostVector& locality) {
        locality_hosts.push_back(std::move(locality));
      });
  return std::make_shared<Upstream::HostsPerLocalityImpl>(std::move(locality_hosts),
                                                          has_local_locality);
}
} // namespace

bool DynamicModuleCluster::addHosts(
    const std::vector<std::string>& addresses, const std::vector<uint32_t>& weights,
    const std::vector<std::string>& regions, const std::vector<std::string>& zones,
    const std::vector<std::string>& sub_zones,
    const std::vector<std::vector<std::tuple<std::string, std::string, std::string>>>& metadata,
    std::vector<Upstream::HostSharedPtr>& result_hosts, uint32_t priority) {
  return addHosts(addresses, absl::Span<const absl::string_view>(), weights, regions, zones,
                  sub_zones, metadata, result_hosts, priority);
}

bool DynamicModuleCluster::addHosts(
    const std::vector<std::string>& addresses, absl::Span<const absl::string_view> hostnames,
    const std::vector<uint32_t>& weights, const std::vector<std::string>& regions,
    const std::vector<std::string>& zones, const std::vector<std::string>& sub_zones,
    const std::vector<std::vector<std::tuple<std::string, std::string, std::string>>>& metadata,
    std::vector<Upstream::HostSharedPtr>& result_hosts, uint32_t priority) {
  ASSERT(addresses.size() == weights.size());
  ASSERT(addresses.size() == regions.size());
  ASSERT(addresses.size() == zones.size());
  ASSERT(addresses.size() == sub_zones.size());
  ASSERT(hostnames.empty() || hostnames.size() == addresses.size());
  ASSERT(metadata.empty() || metadata.size() == addresses.size());
  result_hosts.clear();
  result_hosts.reserve(addresses.size());

  // Zone aware load balancing supports only priority 0 in the local cluster, so apply the check
  // that other cluster types run on their endpoints.
  envoy::config::endpoint::v3::LocalityLbEndpoints endpoints;
  endpoints.set_priority(priority);
  if (const absl::Status status = validateEndpoints({&endpoints}, {}); !status.ok()) {
    ENVOY_LOG(error, "{}", status.message());
    return false;
  }

  auto cluster_info = info();

  // Cross-priority address map maintained by the priority set; used to skip addresses already in
  // the cluster without copying the host set.
  const auto existing_hosts = priority_set_.crossPriorityHostMap();

  for (size_t i = 0; i < addresses.size(); ++i) {
    if (weights[i] == 0 || weights[i] > 128) {
      ENVOY_LOG(error, "Invalid weight {} for host {}.", weights[i], addresses[i]);
      return false;
    }

    Network::Address::InstanceConstSharedPtr resolved_address =
        Network::Utility::parseInternetAddressAndPortNoThrow(addresses[i], false);
    if (resolved_address == nullptr) {
      ENVOY_LOG(error, "Invalid address: {}.", addresses[i]);
      return false;
    }

    // Skip addresses already in the host set. This does not deduplicate within the batch.
    if (existing_hosts != nullptr &&
        existing_hosts->findHost(resolved_address->asString()) != nullptr) {
      continue;
    }

    envoy::config::core::v3::Locality locality_proto;
    if (!regions[i].empty()) {
      locality_proto.set_region(regions[i]);
    }
    if (!zones[i].empty()) {
      locality_proto.set_zone(zones[i]);
    }
    if (!sub_zones[i].empty()) {
      locality_proto.set_sub_zone(sub_zones[i]);
    }
    // Hosts in the same locality share one Locality object instead of each holding a copy.
    auto locality = constLocalitySharedPool()->getObject(locality_proto);

    // Build endpoint metadata if provided.
    Upstream::MetadataConstSharedPtr endpoint_metadata = nullptr;
    if (!metadata.empty() && !metadata[i].empty()) {
      auto md = std::make_shared<envoy::config::core::v3::Metadata>();
      for (const auto& [filter_name, key, value] : metadata[i]) {
        auto& fields = (*md->mutable_filter_metadata())[filter_name];
        (*fields.mutable_fields())[key].set_string_value(value);
      }
      endpoint_metadata = std::move(md);
    }

    const std::string hostname = hostnames.empty() || hostnames[i].empty()
                                     ? cluster_info->name() + addresses[i]
                                     : std::string(hostnames[i]);
    auto host_result = Upstream::HostImpl::create(
        cluster_info, hostname, std::move(resolved_address), std::move(endpoint_metadata), nullptr,
        weights[i], std::move(locality),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig().default_instance(), priority,
        envoy::config::core::v3::UNKNOWN);
    if (!host_result.ok()) {
      ENVOY_LOG(error, "Failed to create host for address: {}.", addresses[i]); // LCOV_EXCL_LINE
      return false;                                                             // LCOV_EXCL_LINE
    }
    result_hosts.emplace_back(std::move(host_result.value()));
  }

  // Every incoming address was already present in the host set, so there is nothing to add. Return
  // without rebuilding and republishing the unchanged host set, which would otherwise fan out a
  // no-op membership update to every worker.
  if (result_hosts.empty()) {
    return true;
  }

  {
    absl::WriterMutexLock lock(host_map_lock_);
    for (const auto& host : result_hosts) {
      host_map_[host.get()] = host;
    }
  }

  if (usesPersistentHostSets()) {
    updateHostsFromSnapshot(priority,
                            persistentHostSet(priority).applyMembershipDelta(result_hosts, {}),
                            result_hosts, {});
  } else {
    const auto& host_set = priority_set_.getOrCreateHostSet(priority);
    Upstream::HostVectorSharedPtr all_hosts(new Upstream::HostVector(host_set.hosts()));
    Upstream::HostVector added_hosts;
    for (const auto& host : result_hosts) {
      all_hosts->emplace_back(host);
      added_hosts.emplace_back(host);
    }

    auto hosts_per_locality = buildHostsPerLocality(*all_hosts, localLocality());

    priority_set_.updateHosts(
        priority, Upstream::HostSetImpl::partitionHosts(all_hosts, std::move(hosts_per_locality)),
        {}, added_hosts, {}, std::nullopt, std::nullopt);
  }

  ENVOY_LOG(debug, "Added {} hosts to dynamic module cluster at priority {}.", result_hosts.size(),
            priority);
  return true;
}

bool DynamicModuleCluster::updateHostHealth(Upstream::HostSharedPtr host,
                                            envoy_dynamic_module_type_host_health health_status) {
  if (host == nullptr) {
    return false;
  }

  // Clear existing EDS health flags and set the new status.
  host->healthFlagClear(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH);
  host->healthFlagClear(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH);

  switch (health_status) {
  case envoy_dynamic_module_type_host_health_Unhealthy:
    host->healthFlagSet(Upstream::Host::HealthFlag::FAILED_EDS_HEALTH);
    break;
  case envoy_dynamic_module_type_host_health_Degraded:
    host->healthFlagSet(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH);
    break;
  case envoy_dynamic_module_type_host_health_Healthy:
    break;
  }

  // A persistent host set re-partitions just this host. Callers resolve the host through
  // `host_map_`, so it is a member.
  if (usesPersistentHostSets()) {
    if (!applyPersistentHealthChange(host)) {
      IS_ENVOY_BUG("health update for a host the persistent host set does not hold");
      return false;
    }
    ENVOY_LOG(debug, "Updated health status for host to {} at priority {}.",
              static_cast<int>(health_status), host->priority());
    return true;
  }

  // Find the priority level that contains this host and trigger a priority set update to
  // propagate the health change to load balancers.
  const auto& host_sets = priority_set_.hostSetsPerPriority();
  for (uint32_t p = 0; p < host_sets.size(); ++p) {
    const auto& hosts = host_sets[p]->hosts();
    for (const auto& h : hosts) {
      if (h.get() == host.get()) {
        auto all_hosts = std::make_shared<Upstream::HostVector>(hosts);
        auto hosts_per_locality = buildHostsPerLocality(*all_hosts, localLocality());
        priority_set_.updateHosts(
            p, Upstream::HostSetImpl::partitionHosts(all_hosts, std::move(hosts_per_locality)), {},
            {}, {}, std::nullopt, std::nullopt);
        ENVOY_LOG(debug, "Updated health status for host to {} at priority {}.",
                  static_cast<int>(health_status), p);
        return true;
      }
    }
  }

  ENVOY_LOG(error, "Host not found in any priority level during health update.");
  return false;
}

Upstream::HostSharedPtr DynamicModuleCluster::findHostByAddress(const std::string& address) {
  const auto host_map = prioritySet().crossPriorityHostMap();
  if (host_map == nullptr) {
    return nullptr;
  }
  return host_map->findHost(address);
}

Upstream::HostSharedPtr DynamicModuleCluster::findHost(void* raw_host_ptr) {
  absl::ReaderMutexLock lock(host_map_lock_);
  auto it = host_map_.find(raw_host_ptr);
  if (it == host_map_.end()) {
    return nullptr;
  }
  return it->second;
}

size_t DynamicModuleCluster::removeHosts(const std::vector<Upstream::HostSharedPtr>& hosts) {
  Upstream::HostVector removed_hosts;
  removed_hosts.reserve(hosts.size());

  // Remove all valid hosts from the map.
  {
    absl::WriterMutexLock lock(host_map_lock_);
    for (const auto& host : hosts) {
      if (host == nullptr) {
        continue;
      }
      auto it = host_map_.find(host.get());
      if (it != host_map_.end()) {
        removed_hosts.emplace_back(host);
        host_map_.erase(it);
      }
    }
  }

  if (removed_hosts.empty()) {
    return 0;
  }

  if (usesPersistentHostSets()) {
    // Hosts keep the priority they were added at, so grouping by it finds each host's set without
    // scanning the priorities.
    std::vector<Upstream::HostVector> removed_by_priority(
        priority_set_.hostSetsPerPriority().size());
    for (const auto& h : removed_hosts) {
      if (h->priority() >= removed_by_priority.size()) {
        IS_ENVOY_BUG("removed host has a priority the cluster does not have");
        continue;
      }
      removed_by_priority[h->priority()].emplace_back(h);
    }
    for (uint32_t priority = 0; priority < removed_by_priority.size(); ++priority) {
      if (!removed_by_priority[priority].empty()) {
        const auto& removed = removed_by_priority[priority];
        updateHostsFromSnapshot(
            priority, persistentHostSet(priority).applyMembershipDelta({}, removed), {}, removed);
      }
    }
    ENVOY_LOG(debug, "Removed {} hosts from dynamic module cluster.", removed_hosts.size());
    return removed_hosts.size();
  }

  // Build a set of removed host pointers for O(1) lookup.
  absl::flat_hash_set<Upstream::Host*> removed_set;
  removed_set.reserve(removed_hosts.size());
  for (const auto& h : removed_hosts) {
    removed_set.insert(h.get());
  }

  // Removed hosts can span multiple priorities, so rebuild and republish every priority that held
  // at least one of them. Republishing only priority 0 would leave stale endpoints on the worker
  // load balancers for higher priorities.
  const auto& host_sets = priority_set_.hostSetsPerPriority();
  for (uint32_t priority = 0; priority < host_sets.size(); ++priority) {
    Upstream::HostVector removed_from_priority;
    Upstream::HostVectorSharedPtr remaining_hosts(new Upstream::HostVector());
    for (const auto& h : host_sets[priority]->hosts()) {
      if (removed_set.find(h.get()) != removed_set.end()) {
        removed_from_priority.emplace_back(h);
      } else {
        remaining_hosts->emplace_back(h);
      }
    }
    if (removed_from_priority.empty()) {
      continue;
    }

    auto hosts_per_locality = buildHostsPerLocality(*remaining_hosts, localLocality());
    priority_set_.updateHosts(
        priority,
        Upstream::HostSetImpl::partitionHosts(remaining_hosts, std::move(hosts_per_locality)), {},
        {}, removed_from_priority, std::nullopt, std::nullopt);
  }

  ENVOY_LOG(debug, "Removed {} hosts from dynamic module cluster.", removed_hosts.size());
  return removed_hosts.size();
}

envoy_dynamic_module_type_http_callout_init_result
DynamicModuleCluster::sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                                      Http::RequestMessagePtr&& message,
                                      uint64_t timeout_milliseconds) {
  if (config_->on_cluster_http_callout_done_ == nullptr) {
    ENVOY_LOG(debug, "dynamic module cluster: HTTP callout requested but "
                     "on_cluster_http_callout_done is not implemented.");
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  Upstream::ThreadLocalCluster* cluster =
      server_context_.clusterManager().getThreadLocalCluster(cluster_name);
  if (!cluster) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  Http::AsyncClient::RequestOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  const uint64_t callout_id = getNextCalloutId();
  auto http_callout_callback =
      std::make_unique<DynamicModuleCluster::HttpCalloutCallback>(*this, callout_id);
  DynamicModuleCluster::HttpCalloutCallback& callback = *http_callout_callback;

  auto request = cluster->httpAsyncClient().send(std::move(message), callback, options);
  if (!request) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  callback.request_ = request;
  http_callouts_.emplace(callout_id, std::move(http_callout_callback));
  *callout_id_out = callout_id;

  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleCluster::HttpCalloutCallback::onSuccess(const Http::AsyncClient::Request&,
                                                          Http::ResponseMessagePtr&& response) {
  // Hold the cluster and copy the callout id since on_cluster_http_callout_done_ might result in
  // operations that affect this callback's lifetime. The lock fails while the cluster waits for the
  // main thread to destroy it, once a worker dropped the last reference.
  std::shared_ptr<DynamicModuleCluster> cluster = cluster_.weak_from_this().lock();
  uint64_t callout_id = callout_id_;

  // request_ is set only after the async client accepts the callout. A callout that send completes
  // inline is already reported by the return code.
  if (cluster == nullptr || !cluster->in_module_cluster_ || request_ == nullptr) {
    cluster_.http_callouts_.erase(callout_id);
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(response->headers().size());
  response->headers().iterate([&headers_vector](
                                  const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  Envoy::Buffer::RawSliceVector body = response->body().getRawSlices(std::nullopt);
  cluster->config_->on_cluster_http_callout_done_(
      cluster.get(), cluster->in_module_cluster_, callout_id,
      envoy_dynamic_module_type_http_callout_result_Success, headers_vector.data(),
      headers_vector.size(), reinterpret_cast<envoy_dynamic_module_type_envoy_buffer*>(body.data()),
      body.size());
  cluster->http_callouts_.erase(callout_id);
}

void DynamicModuleCluster::HttpCalloutCallback::onFailure(const Http::AsyncClient::Request&,
                                                          Http::AsyncClient::FailureReason reason) {
  // Hold the cluster and copy the callout id since on_cluster_http_callout_done_ might result in
  // operations that affect this callback's lifetime. The lock fails while the cluster waits for the
  // main thread to destroy it, once a worker dropped the last reference.
  std::shared_ptr<DynamicModuleCluster> cluster = cluster_.weak_from_this().lock();
  const uint64_t callout_id = callout_id_;

  if (cluster == nullptr || !cluster->in_module_cluster_) {
    cluster_.http_callouts_.erase(callout_id);
    return;
  }

  // request_ is not null if the callout is actually sent to the upstream cluster.
  // This allows us to avoid inlined calls to onFailure() method (which results in a reentrant to
  // the modules) when the async client immediately fails the callout.
  if (request_) {
    envoy_dynamic_module_type_http_callout_result result;
    switch (reason) {
    case Http::AsyncClient::FailureReason::Reset:
      result = envoy_dynamic_module_type_http_callout_result_Reset;
      break;
    case Http::AsyncClient::FailureReason::ExceedResponseBufferLimit:
      result = envoy_dynamic_module_type_http_callout_result_ExceedResponseBufferLimit;
      break;
    }
    // This can run inside a cluster manager update, so report it from a posted callback.
    cluster->dispatcher_.post([weak_cluster = std::weak_ptr<DynamicModuleCluster>(cluster),
                               callout_id, result]() {
      std::shared_ptr<DynamicModuleCluster> cluster = weak_cluster.lock();
      if (cluster == nullptr) {
        return;
      }
      cluster->config_->on_cluster_http_callout_done_(cluster.get(), cluster->in_module_cluster_,
                                                      callout_id, result, nullptr, 0, nullptr, 0);
    });
  }

  cluster->http_callouts_.erase(callout_id);
}

// =================================================================================================
// DynamicModuleLoadBalancer
// =================================================================================================

namespace {
// Process-wide registry of live `DynamicModuleLoadBalancer` instances, consulted by the async
// host selection completion ABI callback to validate the raw pointer it receives from the module.
absl::Mutex& activeDynamicModuleLoadBalancersMutex() {
  static auto* m = new absl::Mutex();
  return *m;
}

absl::flat_hash_set<const DynamicModuleLoadBalancer*>& activeDynamicModuleLoadBalancers()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(activeDynamicModuleLoadBalancersMutex()) {
  static auto* s = new absl::flat_hash_set<const DynamicModuleLoadBalancer*>();
  return *s;
}

void registerActiveDynamicModuleLoadBalancer(const DynamicModuleLoadBalancer* lb) {
  absl::MutexLock lock(activeDynamicModuleLoadBalancersMutex());
  activeDynamicModuleLoadBalancers().insert(lb);
}

void unregisterActiveDynamicModuleLoadBalancer(const DynamicModuleLoadBalancer* lb) {
  absl::MutexLock lock(activeDynamicModuleLoadBalancersMutex());
  activeDynamicModuleLoadBalancers().erase(lb);
}
} // namespace

bool DynamicModuleLoadBalancer::withActiveInstance(
    const DynamicModuleLoadBalancer* lb,
    absl::FunctionRef<void(const DynamicModuleLoadBalancer&)> f) {
  absl::MutexLock lock(activeDynamicModuleLoadBalancersMutex());
  if (!activeDynamicModuleLoadBalancers().contains(lb)) {
    return false;
  }
  f(*lb);
  return true;
}

DynamicModuleLoadBalancer::DynamicModuleLoadBalancer(
    const DynamicModuleClusterHandleSharedPtr& handle, const Upstream::PrioritySet& priority_set)
    : handle_(handle), priority_set_(priority_set),
      async_selections_(std::make_shared<DynamicModuleAsyncHostSelectionRegistry>(
          handle->cluster_->server_context_.threadLocal().dispatcher())) {
  // Register before invoking any module hook so a concurrent async host selection completion can
  // validate its raw pointer against a live instance.
  registerActiveDynamicModuleLoadBalancer(this);
  in_module_lb_ =
      handle_->cluster_->config()->on_cluster_lb_new_(handle_->cluster_->inModuleCluster(), this);

  // Register for host membership updates only when the module provided a load balancer. A null load
  // balancer means the module reported a configuration error, so no later hook may run against it.
  // The callback drops the per-host data of removed hosts whether or not the module implements the
  // hook, and calls the hook only when it does. Subscribe on the worker local priority set so the
  // callback list is only mutated on this worker thread.
  if (in_module_lb_ == nullptr) {
    return;
  }
  if (handle_->cluster_->config()->on_cluster_lb_on_host_membership_update_ == nullptr) {
    member_update_cb_ = priority_set_.addMemberUpdateCb(
        [this](const Upstream::HostVector&, const Upstream::HostVector& hosts_removed) {
          dropRemovedHostData(hosts_removed);
        });
  } else {
    priority_update_cb_ = priority_set_.addPriorityUpdateCb(
        [this](uint32_t priority, const Upstream::HostVector&, const Upstream::HostVector&) {
          updated_priorities_.push_back(priority);
        });
    member_update_cb_ = priority_set_.addMemberUpdateCb(
        [this](const Upstream::HostVector& hosts_added, const Upstream::HostVector& hosts_removed) {
          dropRemovedHostData(hosts_removed);
          hosts_added_ = &hosts_added;
          hosts_removed_ = &hosts_removed;
          handle_->cluster_->config()->on_cluster_lb_on_host_membership_update_(
              this, in_module_lb_, hosts_added.size(), hosts_removed.size());
          hosts_added_ = nullptr;
          hosts_removed_ = nullptr;
          updated_priorities_.clear();
          health_changed_hosts_.reset();
          health_changed_hosts_known_ = false;
        });
  }
}

const Upstream::HostVector* DynamicModuleLoadBalancer::healthChangedHosts() {
  if (hosts_added_ == nullptr) {
    return nullptr;
  }
  if (!health_changed_hosts_known_) {
    health_changed_hosts_known_ = true;
    Upstream::HostVector hosts;
    const auto& host_sets = priority_set_.hostSetsPerPriority();
    for (const uint32_t priority : updated_priorities_) {
      const auto* host_set = priority < host_sets.size()
                                 ? dynamic_cast<const PersistentHostSet*>(host_sets[priority].get())
                                 : nullptr;
      auto changed = host_set != nullptr ? host_set->healthChangedHosts() : std::nullopt;
      if (!changed.has_value()) {
        return nullptr;
      }
      hosts.insert(hosts.end(), changed->begin(), changed->end());
    }
    health_changed_hosts_ = std::move(hosts);
  }
  return health_changed_hosts_.has_value() ? &*health_changed_hosts_ : nullptr;
}

DynamicModuleLoadBalancer::~DynamicModuleLoadBalancer() {
  // Unregister before tearing down module-side state so any concurrent async host selection
  // completion observes the instance as gone and drops the event.
  unregisterActiveDynamicModuleLoadBalancer(this);
  async_selections_->onLoadBalancerDestroyed();
  if (in_module_lb_ != nullptr && handle_->cluster_->config()->on_cluster_lb_destroy_ != nullptr) {
    handle_->cluster_->config()->on_cluster_lb_destroy_(in_module_lb_);
  }
}

Upstream::HostSelectionResponse
DynamicModuleLoadBalancer::chooseHost(Upstream::LoadBalancerContext* context) {
  if (in_module_lb_ == nullptr) {
    return {nullptr};
  }

  // Capture the worker dispatcher for the worker timer callbacks. Sticky: keep any previously
  // captured dispatcher when this call has no connection, since the worker dispatcher is stable for
  // the worker's life.
  const auto* connection = context != nullptr ? context->downstreamConnection() : nullptr;
  if (connection != nullptr) {
    worker_dispatcher_.store(&connection->dispatcher(), std::memory_order_release);
  }
  // Register the per-selection cancellation flag before calling into the module. The module's
  // choose_host may spawn a background thread that calls async_host_selection_complete, which reads
  // it. Publishing it beforehand establishes a happens-before relationship via the thread::spawn
  // synchronization in the module.
  //
  // The flag and the registry entry are keyed by `context`, not held in a single slot on this load
  // balancer, because a worker serves many concurrent async selections. A single slot would let a
  // cancellation on one selection suppress the completion of an unrelated one.
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  async_selections_->add(context, cancelled);

  envoy_dynamic_module_type_cluster_host_envoy_ptr host_ptr = nullptr;
  envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr async_handle = nullptr;
  // Bound the lifetime of any filter state views the module reads during host selection to this
  // callback. The guard clears the backing storage when chooseHost returns.
  ClusterLbFilterStateScratchGuard filter_state_scratch_guard;
  handle_->cluster_->config()->on_cluster_lb_choose_host_(in_module_lb_, context, &host_ptr,
                                                          &async_handle);

  if (async_handle != nullptr) {
    // The module completes this selection later. The `cancelable` holds the registry, so it can
    // drop its entry after this load balancer is gone, and the config, so the module stays loaded.
    auto cancelable = std::make_unique<DynamicModuleAsyncHostSelectionHandle>(
        async_handle, in_module_lb_, handle_->cluster_->config(), std::move(cancelled),
        async_selections_, context);
    return Upstream::HostSelectionResponse{nullptr, std::move(cancelable)};
  }

  // Synchronous result or no host. Nothing will complete for this context, so drop its entry. The
  // flag drops a completion the module made inside choose_host, which posted before this returned,
  // instead of letting it reach a router that never waited for it.
  cancelled->store(true, std::memory_order_release);
  async_selections_->remove(context);

  if (host_ptr == nullptr) {
    return {nullptr};
  }

  // Look up the host shared pointer from the raw pointer.
  auto host = handle_->cluster_->findHost(host_ptr);
  return {host};
}

DynamicModuleAsyncHostSelectionHandle::~DynamicModuleAsyncHostSelectionHandle() {
  // Mark the selection done and drop its entry first, so neither a posted nor a later completion
  // touches a LoadBalancerContext the router is about to reclaim.
  cancelled_->store(true, std::memory_order_release);
  if (registry_ != nullptr) {
    registry_->remove(context_);
  }
  // Release the module-side async handle. The cancel hook runs once for every handle, after a
  // delivered result as well as on cancellation, and the module releases the handle there.
  if (async_handle_ != nullptr && config_ != nullptr &&
      config_->on_cluster_lb_cancel_host_selection_ != nullptr) {
    config_->on_cluster_lb_cancel_host_selection_(in_module_lb_, async_handle_);
    async_handle_ = nullptr;
  }
}

void DynamicModuleAsyncHostSelectionHandle::cancel() {
  cancelled_->store(true, std::memory_order_release);
}

const Upstream::PrioritySet& DynamicModuleLoadBalancer::prioritySet() const {
  return priority_set_;
}

bool DynamicModuleLoadBalancer::setHostData(uint32_t priority, size_t index, uintptr_t data) {
  const auto& host_sets = prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return false;
  }
  const Upstream::Host* host = hosts[index].get();
  if (data == 0) {
    per_host_data_.erase(host);
  } else {
    per_host_data_[host] = data;
  }
  return true;
}

bool DynamicModuleLoadBalancer::getHostData(uint32_t priority, size_t index,
                                            uintptr_t* data) const {
  const auto& host_sets = prioritySet().hostSetsPerPriority();
  if (priority >= host_sets.size()) {
    return false;
  }
  const auto& hosts = host_sets[priority]->hosts();
  if (index >= hosts.size()) {
    return false;
  }
  auto it = per_host_data_.find(hosts[index].get());
  if (it != per_host_data_.end()) {
    *data = it->second;
  } else {
    *data = 0;
  }
  return true;
}

void DynamicModuleLoadBalancer::dropRemovedHostData(const Upstream::HostVector& hosts_removed) {
  for (const auto& host : hosts_removed) {
    per_host_data_.erase(host.get());
  }
}

// =================================================================================================
// DynamicModuleClusterFactory
// =================================================================================================

absl::StatusOr<std::pair<Upstream::ClusterImplBaseSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
DynamicModuleClusterFactory::createClusterWithConfig(
    const envoy::config::cluster::v3::Cluster& cluster,
    const envoy::extensions::clusters::dynamic_modules::v3::ClusterConfig& proto_config,
    Upstream::ClusterFactoryContext& context) {

  // CLUSTER_PROVIDED uses the module's load balancer; the native policies use Envoy's factory
  // load balancer, with the module supplying only host discovery.
  const auto policy = cluster.lb_policy();
  const bool is_module_lb = (policy == envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED);
  const bool is_native_lb = (policy == envoy::config::cluster::v3::Cluster::LEAST_REQUEST ||
                             policy == envoy::config::cluster::v3::Cluster::ROUND_ROBIN ||
                             policy == envoy::config::cluster::v3::Cluster::RANDOM ||
                             policy == envoy::config::cluster::v3::Cluster::RING_HASH ||
                             policy == envoy::config::cluster::v3::Cluster::MAGLEV);

  if (!is_module_lb && !is_native_lb) {
    return absl::InvalidArgumentError(
        fmt::format("cluster: LB policy {} is not valid for cluster type "
                    "'envoy.clusters.dynamic_modules'. Supported policies are CLUSTER_PROVIDED, "
                    "LEAST_REQUEST, ROUND_ROBIN, RANDOM, RING_HASH, and MAGLEV.",
                    envoy::config::cluster::v3::Cluster::LbPolicy_Name(policy)));
  }
  // Native policies read the flat host vectors on every update, which this option exists to avoid.
  const bool config_enables_persistent_host_partitions =
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto_config, use_persistent_host_partitions, false);
  if (config_enables_persistent_host_partitions && !is_module_lb) {
    return absl::InvalidArgumentError(
        fmt::format("cluster: use_persistent_host_partitions requires LB policy CLUSTER_PROVIDED, "
                    "got {}.",
                    envoy::config::cluster::v3::Cluster::LbPolicy_Name(policy)));
  }

  Server::Configuration::ServerFactoryContext& server_context = context.serverFactoryContext();
  Stats::Scope& server_scope = server_context.serverScope();

  // Extract cluster_config from the Any field.
  std::string cluster_config_bytes;
  if (proto_config.has_cluster_config()) {
    auto config_or_error = MessageUtil::knownAnyToBytes(proto_config.cluster_config());
    if (!config_or_error.ok()) {
      Envoy::Extensions::DynamicModules::incrementLoadFailure(
          server_context, proto_config.cluster_name(),
          Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
      return config_or_error.status();
    }
    cluster_config_bytes = std::move(config_or_error.value());
  }

  // Load the dynamic module. Dynamic module clusters do not support remote module sources, so no
  // init manager or async callback is passed; only the synchronous local-file and by-name paths
  // can succeed here.
  const auto& module_config = proto_config.dynamic_module_config();
  auto load_result = Envoy::Extensions::DynamicModules::newDynamicModuleByConfig(
      module_config, proto_config.cluster_name(), context.serverFactoryContext());
  RETURN_IF_NOT_OK_REF(load_result.status());
  auto dynamic_module = std::move(load_result->loaded);

  // Create the cluster configuration.
  auto config_or_error = DynamicModuleClusterConfig::create(
      proto_config.cluster_name(), cluster_config_bytes, std::move(dynamic_module), server_scope,
      is_module_lb, server_context.mainThreadDispatcher());
  if (!config_or_error.ok()) {
    Envoy::Extensions::DynamicModules::incrementLoadFailure(
        server_context, proto_config.cluster_name(),
        Envoy::Extensions::DynamicModules::ConfigInitErrorStat);
    return config_or_error.status();
  }
  auto& config = *config_or_error.value();
  config.use_persistent_host_partitions_ |= config_enables_persistent_host_partitions;
  if (config.persistent_host_partitions_refused_) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "dynamic module cluster '{}': persistent host partitions require lb_policy "
                        "CLUSTER_PROVIDED, got {}",
                        cluster.name(), envoy::config::cluster::v3::Cluster::LbPolicy_Name(policy));
  }

  // Create the cluster. A worker can drop the last reference to it, for example after a worker
  // event, so the deleter hands the cluster to the main thread.
  absl::Status creation_status = absl::OkStatus();
  auto new_cluster = std::shared_ptr<DynamicModuleCluster>(
      new DynamicModuleCluster(cluster, std::move(config_or_error.value()), context,
                               creation_status),
      [](DynamicModuleCluster* cluster) {
        if (Thread::MainThread::isMainOrTestThread()) {
          delete cluster;
          return;
        }
        cluster->dispatcher_.deleteInDispatcherThread(
            std::unique_ptr<const Event::DispatcherThreadDeletable>(cluster));
      });
  RETURN_IF_NOT_OK(creation_status);
  RETURN_IF_NOT_OK(new_cluster->initializeInModuleCluster());

  // Create the thread-aware load balancer only if the module provides LB (CLUSTER_PROVIDED).
  // For native LB policies, return nullptr so the cluster manager builds the native factory LB.
  Upstream::ThreadAwareLoadBalancerPtr lb;
  if (cluster.lb_policy() == envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED) {
    auto handle = std::make_shared<DynamicModuleClusterHandle>(new_cluster);
    lb = std::make_unique<DynamicModuleThreadAwareLoadBalancer>(handle);
  }

  // The cluster manager gets its own pointer, whose deleter tells the cluster that it was released.
  return std::make_pair(
      Upstream::ClusterImplBaseSharedPtr(new_cluster.get(),
                                         [new_cluster](Upstream::ClusterImplBase*) mutable {
                                           new_cluster->released_ = true;
                                           new_cluster.reset();
                                         }),
      std::move(lb));
}

REGISTER_FACTORY(DynamicModuleClusterFactory, Upstream::ClusterFactory);

} // namespace DynamicModules
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy
