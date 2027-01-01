#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/original_dst/v3/original_dst.pb.h"
#include "envoy/extensions/clusters/original_dst/v3/original_dst.pb.validate.h"
#include "envoy/secret/secret_manager.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/stats/scope.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/empty_string.h"
#include "source/common/common/logger.h"
#include "source/common/config/metadata.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/original_dst/original_dst_host_cache.h"

#include "absl/base/attributes.h"

namespace Envoy {
namespace Upstream {

class OriginalDstClusterFactory;
class OriginalDstClusterTest;

struct HostsForAddress {
  HostsForAddress(HostSharedPtr& host) : host_(host), used_(true) {}

  // Primary host for the address. This is set by the first worker that posts
  // to the main to add a host. The field is read by all workers.
  const HostSharedPtr host_;
  // Hosts that are added concurrently with host_ are stored in this list.
  // This is populated by the subsequent workers that have not received the
  // updated table with set host_. The field is only accessed from the main
  // thread.
  std::vector<HostSharedPtr> hosts_;
  // Marks as recently used by load balancers.
  std::atomic<bool> used_;
};

using HostsForAddressSharedPtr = std::shared_ptr<HostsForAddress>;
using HostMultiMap = absl::flat_hash_map<std::string, HostsForAddressSharedPtr>;
using HostMultiMapSharedPtr = std::shared_ptr<HostMultiMap>;
using HostMultiMapConstSharedPtr = std::shared_ptr<const HostMultiMap>;

class OriginalDstCluster;

// Handle object whose sole purpose is to ensure that the destructor of the inner OriginalDstCluster
// is called on the main thread.
class OriginalDstClusterHandle {
public:
  OriginalDstClusterHandle(std::shared_ptr<OriginalDstCluster> cluster)
      : cluster_(std::move(cluster)) {}
  ~OriginalDstClusterHandle();

private:
  std::shared_ptr<OriginalDstCluster> cluster_;
  friend class OriginalDstCluster;
};

using OriginalDstClusterHandleSharedPtr = std::shared_ptr<OriginalDstClusterHandle>;

/**
 * The OriginalDstCluster is a dynamic cluster that automatically adds hosts as needed based on the
 * original destination address of the downstream connection. These hosts are also automatically
 * cleaned up after they have not seen traffic for a configurable cleanup interval time
 * ("cleanup_interval_ms").
 */
class OriginalDstCluster : public ClusterImplBase {
public:
  // Worker-local host cache: the number of hosts a sweep timer tick inspects before the ticks are
  // made more frequent, and the shortest tick period.
  static constexpr uint64_t kWorkerLocalSweepBudget = 64;
  static constexpr uint64_t kWorkerLocalMinSweepTickMs = 10;

  ~OriginalDstCluster() override {
    ASSERT_IS_MAIN_OR_TEST_THREAD();
    if (cleanup_timer_ != nullptr) {
      cleanup_timer_->disableTimer();
    }
  }

  // Upstream::Cluster
  InitializePhase initializePhase() const override { return InitializePhase::Primary; }

  /**
   * Special Load Balancer for Original Dst Cluster.
   *
   * Load balancer gets called with the downstream context which can be used to make sure the
   * Original Dst cluster has a Host for the original destination. Normally load balancers can't
   * modify clusters, but in this case we access a singleton OriginalDstCluster that we can ask to
   * add hosts on demand. Additions are synced with all other threads so that the host set in the
   * cluster remains (eventually) consistent. If multiple threads add a host to the same upstream
   * address then two distinct HostSharedPtr's (with the same upstream IP address) will be added,
   * and both of them will eventually time out.
   */
  class LoadBalancer : public Upstream::LoadBalancer {
  public:
    LoadBalancer(const OriginalDstClusterHandleSharedPtr& parent, const PrioritySet& priority_set)
        : parent_(parent), http_header_name_(parent->cluster_->httpHeaderName()),
          metadata_key_(parent->cluster_->metadataKey()),
          port_override_(parent->cluster_->portOverride()),
          host_map_(parent->cluster_->getCurrentHostMap()) {
      member_update_cb_ =
          priority_set.addMemberUpdateCb([this](const HostVector&, const HostVector&) {
            host_map_ = parent_->cluster_->getCurrentHostMap();
          });
    }

    // Upstream::LoadBalancer
    HostSelectionResponse chooseHost(LoadBalancerContext* context) override;
    // Preconnecting is not implemented for OriginalDstCluster
    HostConstSharedPtr peekAnotherHost(LoadBalancerContext*) override { return nullptr; }
    // Pool selection not implemented for OriginalDstCluster
    std::optional<Upstream::SelectedPoolAndConnection>
    selectExistingConnection(Upstream::LoadBalancerContext* /*context*/,
                             const Upstream::Host& /*host*/,
                             std::vector<uint8_t>& /*hash_key*/) override {
      return std::nullopt;
    }
    // Lifetime tracking not implemented for OriginalDstCluster
    OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetimeCallbacks() override {
      return {};
    }

    Network::Address::InstanceConstSharedPtr filterStateOverrideHost(LoadBalancerContext* context);
    Network::Address::InstanceConstSharedPtr requestOverrideHost(LoadBalancerContext* context) {
      return OriginalDstCluster::requestOverrideHost(context, http_header_name_,
                                                     *parent_->cluster_->info());
    }
    Network::Address::InstanceConstSharedPtr metadataOverrideHost(LoadBalancerContext* context) {
      return OriginalDstCluster::metadataOverrideHost(context, metadata_key_,
                                                      *parent_->cluster_->info());
    }

  private:
    const OriginalDstClusterHandleSharedPtr parent_;
    // The optional original host provider that extracts the address from HTTP header map.
    const std::optional<Http::LowerCaseString>& http_header_name_;
    const std::optional<Config::MetadataKey>& metadata_key_;
    const std::optional<uint32_t> port_override_;
    HostMultiMapConstSharedPtr host_map_;
    Common::CallbackHandlePtr member_update_cb_;
  };

  /**
   * Load balancer used when `worker_local_host_cache` is configured. Each worker owns the hosts
   * it routes to in a `WorkerLocalHostCache` and removes idle ones from its own timer. Nothing is
   * posted to the main thread and the cluster's PrioritySet stays empty.
   */
  class WorkerLocalLoadBalancer : public Upstream::LoadBalancer {
  public:
    explicit WorkerLocalLoadBalancer(const OriginalDstClusterHandleSharedPtr& parent);
    ~WorkerLocalLoadBalancer() override;

    // Upstream::LoadBalancer
    HostSelectionResponse chooseHost(LoadBalancerContext* context) override;
    HostConstSharedPtr peekAnotherHost(LoadBalancerContext*) override { return nullptr; }
    std::optional<Upstream::SelectedPoolAndConnection>
    selectExistingConnection(Upstream::LoadBalancerContext* /*context*/,
                             const Upstream::Host& /*host*/,
                             std::vector<uint8_t>& /*hash_key*/) override {
      return std::nullopt;
    }
    OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetimeCallbacks() override {
      return {};
    }
    void
    forEachLocalHost(const std::function<void(const HostSharedPtr&)>& callback) const override {
      local_cache_.forEachHost(callback);
    }

    size_t cachedHostCount() const { return local_cache_.size(); }
    size_t runIncrementalCleanup(size_t budget);

  private:
    ABSL_ATTRIBUTE_NOINLINE HostSelectionResponse chooseHostFallback(LoadBalancerContext* context);
    ABSL_ATTRIBUTE_NOINLINE HostSelectionResponse createAndInsertHost(
        const OriginalDstIpPortKey& key, Network::Address::InstanceConstSharedPtr dst_host);
    ABSL_ATTRIBUTE_NOINLINE HostSelectionResponse
    logInvalidAddress(const Network::Address::Instance& addr);
    ABSL_ATTRIBUTE_NOINLINE HostSelectionResponse logMissingDestination();
    void onSweepTimer();
    void scheduleSweepTimer();

    const OriginalDstClusterHandleSharedPtr parent_;
    const ClusterInfoConstSharedPtr cluster_info_;
    Network::UpstreamTransportSocketFactory& default_socket_factory_;
    TransportSocketMatchStats& default_socket_match_stats_;
    const std::optional<Http::LowerCaseString>& http_header_name_;
    const std::optional<Config::MetadataKey>& metadata_key_;
    const std::optional<uint32_t> port_override_;
    const std::chrono::milliseconds cleanup_interval_ms_;
    WorkerLocalHostCache local_cache_;
    Event::TimerPtr sweep_timer_;
    uint64_t sweep_budget_{kWorkerLocalSweepBudget};
  };

  const std::optional<Http::LowerCaseString>& httpHeaderName() { return http_header_name_; }
  const std::optional<Config::MetadataKey>& metadataKey() { return metadata_key_; }
  const std::optional<uint32_t> portOverride() { return port_override_; }
  bool workerLocalHostCache() const { return worker_local_host_cache_; }
  std::chrono::milliseconds cleanupIntervalMs() const { return cleanup_interval_ms_; }
  Network::UpstreamTransportSocketFactory& defaultSocketFactory() const {
    return *default_socket_factory_;
  }
  TransportSocketMatchStats& defaultSocketMatchStats() const {
    return *default_socket_match_stats_;
  }
  Event::Dispatcher* workerDispatcher() const;

protected:
  OriginalDstCluster(
      const envoy::config::cluster::v3::Cluster& config,
      const envoy::extensions::clusters::original_dst::v3::OriginalDstCluster& original_dst_config,
      ClusterFactoryContext& context, absl::Status& creation_status);

private:
  friend class OriginalDstClusterFactory;
  friend class OriginalDstClusterTest;

  struct LoadBalancerFactory : public Upstream::LoadBalancerFactory {
    LoadBalancerFactory(const OriginalDstClusterHandleSharedPtr& cluster) : cluster_(cluster) {}

    // Upstream::LoadBalancerFactory
    Upstream::LoadBalancerPtr create(Upstream::LoadBalancerParams params) override {
      if (cluster_->cluster_->workerLocalHostCache()) {
        return std::make_unique<WorkerLocalLoadBalancer>(cluster_);
      }
      return std::make_unique<LoadBalancer>(cluster_, params.priority_set);
    }
    bool recreateOnHostChangeDeprecated() const override { return false; }

    const OriginalDstClusterHandleSharedPtr cluster_;
  };

  struct ThreadAwareLoadBalancer : public Upstream::ThreadAwareLoadBalancer {
    ThreadAwareLoadBalancer(const OriginalDstClusterHandleSharedPtr& cluster) : cluster_(cluster) {}

    // Upstream::ThreadAwareLoadBalancer
    Upstream::LoadBalancerFactorySharedPtr factory() override {
      return std::make_shared<LoadBalancerFactory>(cluster_);
    }
    absl::Status initialize() override { return absl::OkStatus(); }

    const OriginalDstClusterHandleSharedPtr cluster_;
  };

  HostMultiMapConstSharedPtr getCurrentHostMap() {
    absl::ReaderMutexLock lock(host_map_lock_);
    return host_map_;
  }

  void setHostMap(const HostMultiMapConstSharedPtr& new_host_map) {
    absl::WriterMutexLock lock(host_map_lock_);
    host_map_ = new_host_map;
  }

  void addHost(HostSharedPtr&);
  void cleanup();

  // The destination that a request names in the HTTP header or in the dynamic metadata, if the
  // cluster is configured to use it.
  static Network::Address::InstanceConstSharedPtr
  requestOverrideHost(LoadBalancerContext* context,
                      const std::optional<Http::LowerCaseString>& http_header_name,
                      const ClusterInfo& cluster_info);
  static Network::Address::InstanceConstSharedPtr
  metadataOverrideHost(LoadBalancerContext* context,
                       const std::optional<Config::MetadataKey>& metadata_key,
                       const ClusterInfo& cluster_info);

  // ClusterImplBase
  void startPreInit() override { onPreInitComplete(); }

  struct WorkerDispatcherSlot : public ThreadLocal::ThreadLocalObject {
    explicit WorkerDispatcherSlot(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
    Event::Dispatcher& dispatcher_;
  };

  Event::Dispatcher& dispatcher_;
  const std::chrono::milliseconds cleanup_interval_ms_;
  Event::TimerPtr cleanup_timer_;

  absl::Mutex host_map_lock_;
  HostMultiMapConstSharedPtr host_map_ ABSL_GUARDED_BY(host_map_lock_);
  std::optional<Http::LowerCaseString> http_header_name_;
  std::optional<Config::MetadataKey> metadata_key_;
  std::optional<uint32_t> port_override_;
  bool worker_local_host_cache_{false};
  Network::UpstreamTransportSocketFactory* default_socket_factory_{nullptr};
  TransportSocketMatchStats* default_socket_match_stats_{nullptr};
  ThreadLocal::TypedSlotPtr<WorkerDispatcherSlot> worker_dispatcher_slot_;
  friend class OriginalDstClusterFactory;
  friend class OriginalDstClusterHandle;
};

constexpr absl::string_view OriginalDstClusterFilterStateKey =
    "envoy.network.transport_socket.original_dst_address";

class OriginalDstClusterFactory
    : public ConfigurableClusterFactoryBase<
          envoy::extensions::clusters::original_dst::v3::OriginalDstCluster> {
public:
  OriginalDstClusterFactory() : ConfigurableClusterFactoryBase("envoy.cluster.original_dst") {}

private:
  friend class OriginalDstClusterTest;

  // Override to handle both legacy type: ORIGINAL_DST and new cluster_type paths.
  absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
  createClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                    ClusterFactoryContext& context) override;

  absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
  createClusterWithConfig(
      const envoy::config::cluster::v3::Cluster& cluster,
      const envoy::extensions::clusters::original_dst::v3::OriginalDstCluster& proto_config,
      ClusterFactoryContext& context) override;
};

DECLARE_FACTORY(OriginalDstClusterFactory);

} // namespace Upstream
} // namespace Envoy
