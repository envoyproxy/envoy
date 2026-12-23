#include "source/extensions/clusters/dynamic_forward_proxy/cluster.h"

#include <algorithm>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_forward_proxy/v3/cluster.pb.h"
#include "envoy/extensions/clusters/dynamic_forward_proxy/v3/cluster.pb.validate.h"
#include "envoy/router/string_accessor.h"
#include "envoy/stream_info/uint32_accessor.h"

#include "source/common/http/utility.h"
#include "source/common/network/filter_state_proxy_info.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/common/tls/cert_validator/default_validator.h"
#include "source/common/tls/utility.h"
#include "source/extensions/common/dynamic_forward_proxy/dns_cache_manager_impl.h"

namespace Envoy {
namespace Extensions {
namespace Clusters {
namespace DynamicForwardProxy {

namespace {
constexpr absl::string_view DynamicHostFilterStateKey = "envoy.upstream.dynamic_host";
constexpr absl::string_view DynamicPortFilterStateKey = "envoy.upstream.dynamic_port";

class DynamicHostObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(DynamicHostFilterStateKey); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};
class DynamicPortObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(DynamicPortFilterStateKey); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    uint32_t port = 0;
    if (absl::SimpleAtoi(data, &port)) {
      return std::make_unique<StreamInfo::UInt32AccessorImpl>(port);
    }
    return nullptr;
  }
};

bool isProxying(StreamInfo::StreamInfo* stream_info) {
  return stream_info && stream_info->filterState() &&
         stream_info->filterState()->hasData<Network::Http11ProxyInfoFilterState>(
             Network::Http11ProxyInfoFilterState::key());
}

} // namespace

REGISTER_FACTORY(DynamicHostObjectFactory, StreamInfo::FilterState::ObjectFactory);
REGISTER_FACTORY(DynamicPortObjectFactory, StreamInfo::FilterState::ObjectFactory);

Cluster::Cluster(
    const envoy::config::cluster::v3::Cluster& cluster,
    Extensions::Common::DynamicForwardProxy::DnsCacheSharedPtr&& cache,
    const envoy::extensions::clusters::dynamic_forward_proxy::v3::ClusterConfig& config,
    Upstream::ClusterFactoryContext& context,
    Extensions::Common::DynamicForwardProxy::DnsCacheManagerSharedPtr&& cache_manager,
    absl::Status& creation_status)
    : Upstream::BaseDynamicClusterImpl(cluster, context, creation_status),
      dns_cache_manager_(std::move(cache_manager)), dns_cache_(std::move(cache)),
      update_callbacks_handle_(dns_cache_->addUpdateCallbacks(*this)),
      local_info_(context.serverFactoryContext().localInfo()),
      main_thread_dispatcher_(context.serverFactoryContext().mainThreadDispatcher()),
      orig_cluster_config_(cluster),
      allow_coalesced_connections_(config.allow_coalesced_connections()),
      skip_draining_on_resolution_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, skip_draining_on_resolution, true)),
      time_source_(context.serverFactoryContext().timeSource()),
      cm_(context.serverFactoryContext().clusterManager()),
      max_sub_clusters_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config.sub_clusters_config(), max_sub_clusters, 1024)),
      sub_cluster_ttl_(
          PROTOBUF_GET_MS_OR_DEFAULT(config.sub_clusters_config(), sub_cluster_ttl, 300000)),
      sub_cluster_lb_policy_(config.sub_clusters_config().lb_policy()),
      enable_sub_cluster_(config.has_sub_clusters_config()),
      sub_cluster_dns_config_(
          config.has_sub_clusters_config() && config.sub_clusters_config().has_dns_cluster_config()
              ? std::make_optional(config.sub_clusters_config().dns_cluster_config())
              : std::nullopt) {

  if (enable_sub_cluster_) {
    idle_timer_ = main_thread_dispatcher_.createTimer([this]() { checkIdleSubCluster(); });
    idle_timer_->enableTimer(sub_cluster_ttl_);
  }
}

Cluster::~Cluster() {
  if (enable_sub_cluster_) {
    idle_timer_->disableTimer();
    idle_timer_.reset();
  }
  if (cm_.isShutdown()) {
    return;
  }
  // Should remove all sub clusters, otherwise, might be memory leaking.
  // This lock is useless, just make compiler happy.
  absl::WriterMutexLock lock{cluster_map_lock_};
  for (auto it = cluster_map_.cbegin(); it != cluster_map_.cend();) {
    auto cluster_name = it->first;
    ENVOY_LOG(debug, "cluster='{}' removing from cluster_map & cluster manager", cluster_name);
    cluster_map_.erase(it++);
    cm_.removeCluster(cluster_name, true);
  }
}

void Cluster::startPreInit() {
  // If we are attaching to a pre-populated cache we need to initialize our hosts.
  Upstream::HostVector hosts_added;
  Upstream::HostVector hosts_removed;
  dns_cache_->iterateHostMap(
      [&](absl::string_view host, const Common::DynamicForwardProxy::DnsHostInfoSharedPtr& info) {
        absl::Status status = addOrUpdateHost(host, info, hosts_added, hosts_removed);
        if (!status.ok()) {
          ENVOY_LOG(warn, "Failed to add host from cache: {}", status.message());
        }
      });
  // The host map starts empty and the cache iteration keys are unique, so no host can be
  // replaced here.
  ASSERT(hosts_removed.empty());
  if (!hosts_added.empty()) {
    updatePriorityState(hosts_added, hosts_removed);
  }
  onPreInitComplete();
}

bool Cluster::touch(const std::string& cluster_name) {
  absl::ReaderMutexLock lock{cluster_map_lock_};
  const auto cluster_it = cluster_map_.find(cluster_name);
  if (cluster_it != cluster_map_.end()) {
    cluster_it->second->touch();
    return true;
  }
  ENVOY_LOG(debug, "cluster='{}' has been removed while touching", cluster_name);
  return false;
}

void Cluster::checkIdleSubCluster() {
  ASSERT(main_thread_dispatcher_.isThreadSafe());
  {
    // TODO: try read lock first.
    absl::WriterMutexLock lock{cluster_map_lock_};
    for (auto it = cluster_map_.cbegin(); it != cluster_map_.cend();) {
      if (it->second->checkIdle()) {
        auto cluster_name = it->first;
        ENVOY_LOG(debug, "cluster='{}' removing from cluster_map & cluster manager", cluster_name);
        cluster_map_.erase(it++);
        cm_.removeCluster(cluster_name, true);
      } else {
        ++it;
      }
    }
  }
  idle_timer_->enableTimer(sub_cluster_ttl_);
}

std::pair<bool, std::optional<envoy::config::cluster::v3::Cluster>>
Cluster::createSubClusterConfig(const std::string& cluster_name, const std::string& host,
                                const int port) {
  {
    absl::WriterMutexLock lock{cluster_map_lock_};
    const auto cluster_it = cluster_map_.find(cluster_name);
    if (cluster_it != cluster_map_.end()) {
      cluster_it->second->touch();
      return std::make_pair(true, std::nullopt);
    }
    if (cluster_map_.size() >= max_sub_clusters_) {
      ENVOY_LOG(debug, "cluster='{}' create failed due to max sub cluster limitation",
                cluster_name);
      return std::make_pair(false, std::nullopt);
    }
    cluster_map_.emplace(cluster_name, std::make_shared<ClusterInfo>(cluster_name, *this));
  }

  // Inherit configuration from the parent DFP cluster.
  envoy::config::cluster::v3::Cluster config = orig_cluster_config_;

  // Overwrite the name and lb policy. Clear the inherited DFP cluster type so each branch below
  // establishes a fresh discovery type instead of carrying the parent's DFP ClusterConfig.
  config.set_name(cluster_name);
  config.clear_cluster_type();
  config.set_lb_policy(sub_cluster_lb_policy_);

  if (sub_cluster_dns_config_.has_value()) {
    // Use the DnsCluster extension for full DNS configuration.
    config.mutable_cluster_type()->set_name("envoy.cluster.dns");
    std::ignore = config.mutable_cluster_type()->mutable_typed_config()->PackFrom(
        sub_cluster_dns_config_.value());
  } else {
    config.set_type(
        envoy::config::cluster::v3::Cluster_DiscoveryType::Cluster_DiscoveryType_STRICT_DNS);
  }

  // Set endpoint.
  auto load_assignments = config.mutable_load_assignment();
  load_assignments->set_cluster_name(cluster_name);
  load_assignments->clear_endpoints();

  auto socket_address = load_assignments->add_endpoints()
                            ->add_lb_endpoints()
                            ->mutable_endpoint()
                            ->mutable_address()
                            ->mutable_socket_address();
  socket_address->set_address(host);
  socket_address->set_port_value(port);

  return std::make_pair(true, std::make_optional(config));
}

Upstream::HostSelectionResponse Cluster::chooseHost(absl::string_view host,
                                                    Upstream::LoadBalancerContext* context) const {
  uint16_t default_port = 80;
  if (info_->transportSocketMatcher()
          .resolve(nullptr, nullptr)
          .factory_.implementsSecureTransport()) {
    default_port = 443;
  }

  const auto host_attributes = Http::Utility::parseAuthority(host);
  auto dynamic_host = std::string(host_attributes.host_);
  auto port = host_attributes.port_.value_or(default_port);

  // cluster name is prefix + host + port
  auto cluster_name = "DFPCluster:" + dynamic_host + ":" + std::to_string(port);

  // try again to get the sub cluster.
  auto cluster = cm_.getThreadLocalCluster(cluster_name);
  if (cluster == nullptr) {
    ENVOY_LOG(debug, "cluster='{}' get thread local failed, too short ttl?", cluster_name);
    return {nullptr};
  }

  return cluster->loadBalancer().chooseHost(context);
}

Cluster::ClusterInfo::ClusterInfo(std::string cluster_name, Cluster& parent)
    : cluster_name_(cluster_name), parent_(parent) {
  ENVOY_LOG(debug, "cluster='{}' ClusterInfo created", cluster_name_);
  touch();
}

void Cluster::ClusterInfo::touch() {
  ENVOY_LOG(debug, "cluster='{}' updating last used time", cluster_name_);
  last_used_time_ = parent_.time_source_.monotonicTime().time_since_epoch();
}

// checkIdle run in the main thread.
bool Cluster::ClusterInfo::checkIdle() {
  ASSERT(parent_.main_thread_dispatcher_.isThreadSafe());

  const std::chrono::steady_clock::duration now_duration =
      parent_.main_thread_dispatcher_.timeSource().monotonicTime().time_since_epoch();
  auto last_used_time = last_used_time_.load();
  ENVOY_LOG(debug, "cluster='{}' TTL check: now={} last_used={} TTL {}", cluster_name_,
            now_duration.count(), last_used_time.count(), parent_.sub_cluster_ttl_.count());

  if ((now_duration - last_used_time) > parent_.sub_cluster_ttl_) {
    ENVOY_LOG(debug, "cluster='{}' TTL expired", cluster_name_);
    return true;
  }
  return false;
}

absl::Status Cluster::addOrUpdateHost(
    absl::string_view host,
    const Extensions::Common::DynamicForwardProxy::DnsHostInfoSharedPtr& host_info,
    Upstream::HostVector& hosts_added, Upstream::HostVector& hosts_removed) {
  Upstream::LogicalHostSharedPtr emplaced_host;
  Upstream::LogicalHostSharedPtr moved_host;
  Network::Address::InstanceConstSharedPtr old_address;
  {
    absl::WriterMutexLock lock{host_map_lock_};

    // NOTE: Right now we allow a DNS cache to be shared between multiple clusters. Though we have
    // connection/request circuit breakers on the cluster, we don't have any way to control the
    // maximum hosts on a cluster. We currently assume that host data shared via shared pointer is
    // a marginal memory cost above that already used by connections and requests, so relying on
    // connection/request circuit breakers is sufficient. We may have to revisit this in the
    // future.
    const auto host_map_it = host_map_.find(host);
    if (host_map_it != host_map_.end()) {
      ASSERT(host_info == host_map_it->second.shared_host_info_);
      if (skip_draining_on_resolution_) {
        // If we only have an address change, we can do that swap inline without replacing the host.
        // The appropriate R/W locking is in place to allow this. The details of this locking are:
        //  - Hosts are not thread local, they are global.
        //  - We take a read lock when reading the address and a write lock when changing it.
        //  - Address updates are very rare.
        //  - Address reads are only done when a connection is being made and a "real" host
        //    description is created or the host is queried via the admin endpoint. Both of
        //    these operations are relatively rare and the read lock is held for a short period
        //    of time.
        //
        // TODO(mattklein123): Right now the dynamic forward proxy / DNS cache works similar to how
        //                     logical DNS works, meaning that we only store a single address per
        //                     resolution. It would not be difficult to also expose strict DNS
        //                     semantics, meaning the cache would expose multiple addresses and the
        //                     cluster would create multiple logical hosts based on those addresses.
        //                     We will leave this is a follow up depending on need.
        ENVOY_LOG(debug, "updating dfproxy cluster host address '{}'", host);
        moved_host = host_map_it->second.logical_host_;
        old_address = moved_host->address();
        moved_host->setNewAddresses(host_info->address(), host_info->addressList(),
                                    dummy_lb_endpoint_);
      } else {
        ENVOY_LOG(debug, "replacing dfproxy cluster host '{}' on address change", host);
      }
    } else {
      ENVOY_LOG(debug, "adding new dfproxy cluster host '{}'", host);
    }

    if (moved_host == nullptr) {
      auto host_or_error = Upstream::LogicalHost::create(
          info(), std::string{host}, host_info->address(), host_info->addressList(),
          dummy_locality_lb_endpoint_, dummy_lb_endpoint_, nullptr);
      RETURN_IF_NOT_OK_REF(host_or_error.status());

      if (host_map_it != host_map_.end()) {
        // Publish the replaced host as removed so that workers drain its connection pools. The
        // replacement is only done after the new host is successfully created, so a creation
        // failure leaves the existing host in place.
        hosts_removed.emplace_back(host_map_it->second.logical_host_);
        host_map_.erase(host_map_it);
      }
      emplaced_host =
          host_map_
              .try_emplace(host, host_info,
                           std::shared_ptr<Upstream::LogicalHost>(host_or_error->release()))
              .first->second.logical_host_;
    }
  }

  if (moved_host != nullptr) {
    // A host whose add is still queued is not in the priority set yet, and its add uses its current
    // address. Updating the cross priority host map can copy that map, so it runs once the host map
    // lock that worker host lookups take is released. It runs on the main thread, as this function
    // does.
    if (!pending_hosts_added_.contains(Upstream::HostSharedPtr{moved_host})) {
      priority_set_.updateCrossPriorityHostAddress(moved_host, old_address);
      // When the host that holds the new address has a queued removal, the queued host updates are
      // published now, so that this host can take the address that removal frees unless a queued
      // add takes it first. The publish carries the host away from its old address but not to its
      // new one, which workers see with the next update. Neither a proxied host, which has no
      // address, nor a host whose primary address did not change publishes early.
      const Network::Address::InstanceConstSharedPtr new_address = moved_host->address();
      if (new_address != nullptr &&
          (old_address == nullptr || old_address->asStringView() != new_address->asStringView()) &&
          queuedRemovalHoldsAddress(new_address->asStringView())) {
        host_update_flush_->cancel();
        flushHostUpdates();
        priority_set_.updateCrossPriorityHostAddress(moved_host, old_address);
      }
    }
    return absl::OkStatus();
  }

  ASSERT(emplaced_host);
  hosts_added.emplace_back(emplaced_host);
  return absl::OkStatus();
}

absl::Status Cluster::onDnsHostAddOrUpdate(
    const std::string& host,
    const Extensions::Common::DynamicForwardProxy::DnsHostInfoSharedPtr& host_info) {
  ENVOY_LOG(debug, "Adding host info for {}", host);

  Upstream::HostVector hosts_added;
  Upstream::HostVector hosts_removed;
  RETURN_IF_NOT_OK(addOrUpdateHost(host, host_info, hosts_added, hosts_removed));
  if (!hosts_added.empty() || !hosts_removed.empty()) {
    if (coalesceHostUpdates()) {
      queueHostUpdate(hosts_added, hosts_removed);
    } else {
      updatePriorityState(hosts_added, hosts_removed);
    }
  }
  return absl::OkStatus();
}

bool Cluster::queuedRemovalHoldsAddress(absl::string_view address) const {
  // The cross priority host map keys each host by its current address, so a queued removal can
  // hold this address only if it sits at it. Checking that first keeps the map from being read,
  // which on the flat backing makes the next change to the map copy all of it.
  const bool removal_at_address =
      std::any_of(pending_hosts_removed_.begin(), pending_hosts_removed_.end(),
                  [address](const Upstream::HostSharedPtr& removed) {
                    const Network::Address::InstanceConstSharedPtr removed_address =
                        removed->address();
                    return removed_address != nullptr && removed_address->asStringView() == address;
                  });
  if (!removal_at_address) {
    return false;
  }
  const Upstream::HostSharedPtr holder = priority_set_.crossPriorityHostMap()->findHost(address);
  return std::find(pending_hosts_removed_.begin(), pending_hosts_removed_.end(), holder) !=
         pending_hosts_removed_.end();
}

bool Cluster::coalesceHostUpdates() {
  // Outlier detection and health checking attach per-host state from the member update callback,
  // which has to run before the DNS cache wakes the requests waiting on the host. Publishing
  // immediately also keeps them from seeing a host removed that was never published to them, and
  // the health checker does not check the session it looks up for a removed host.
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.dfp_cluster_coalesce_host_updates") &&
      outlierDetector() == nullptr && healthChecker() == nullptr) {
    if (host_update_flush_ == nullptr) {
      host_update_flush_ =
          main_thread_dispatcher_.createSchedulableCallback([this]() { flushHostUpdates(); });
    }
    return true;
  }
  // Keep queueing until the scheduled flush runs, so every publish carries its exact delta.
  return host_update_flush_ != nullptr && host_update_flush_->enabled();
}

void Cluster::queueHostUpdate(const Upstream::HostVector& hosts_added,
                              const Upstream::HostVector& hosts_removed) {
  ASSERT(main_thread_dispatcher_.isThreadSafe());
  pending_hosts_added_.insert(hosts_added.begin(), hosts_added.end());
  for (const auto& host : hosts_removed) {
    // A host added and removed before the next publish is not added, but is still published as
    // removed: workers may have opened connection pools to it through the host map.
    pending_hosts_added_.erase(host);
    pending_hosts_removed_.push_back(host);
  }
  if (!host_update_flush_->enabled()) {
    // Publish at the end of this event loop pass, after the events the pass already holds, so the
    // DNS results among them share one publish. Publishing before the loop polls for new events
    // keeps an event that becomes ready later, such as a cluster update, from destroying the
    // cluster with the publish pending, which would leave the pools that requests opened to these
    // hosts through the host map undrained.
    host_update_flush_->scheduleCallbackCurrentIteration();
  }
}

void Cluster::flushHostUpdates() {
  Upstream::HostVector added(pending_hosts_added_.begin(), pending_hosts_added_.end());
  Upstream::HostVector removed = std::move(pending_hosts_removed_);
  pending_hosts_added_.clear();
  pending_hosts_removed_.clear();
  if (!added.empty() || !removed.empty()) {
    // updatePriorityState rebuilds the full host set from host_map_, so one call publishes every
    // change queued since the last publish, as one update per worker.
    updatePriorityState(added, removed);
  }
}

void Cluster::updatePriorityState(const Upstream::HostVector& hosts_added,
                                  const Upstream::HostVector& hosts_removed) {
  Upstream::PriorityStateManager priority_state_manager(*this, local_info_, nullptr);
  priority_state_manager.initializePriorityFor(dummy_locality_lb_endpoint_);
  {
    absl::ReaderMutexLock lock{host_map_lock_};
    for (const auto& host : host_map_) {
      priority_state_manager.registerHostForPriority(host.second.logical_host_,
                                                     dummy_locality_lb_endpoint_);
    }
  }
  priority_state_manager.updateClusterPrioritySet(
      0, std::move(priority_state_manager.priorityState()[0].first), hosts_added, hosts_removed,
      std::nullopt, std::nullopt, std::nullopt);
}

void Cluster::onDnsHostRemove(const std::string& host) {
  Upstream::HostVector hosts_removed;
  {
    absl::WriterMutexLock lock{host_map_lock_};
    const auto host_map_it = host_map_.find(host);
    ASSERT(host_map_it != host_map_.end());
    hosts_removed.emplace_back(host_map_it->second.logical_host_);
    host_map_.erase(host);
    ENVOY_LOG(debug, "removing dfproxy cluster host '{}'", host);
  }
  if (coalesceHostUpdates()) {
    queueHostUpdate({}, hosts_removed);
  } else {
    updatePriorityState({}, hosts_removed);
  }
}

Upstream::HostSelectionResponse
Cluster::LoadBalancer::chooseHost(Upstream::LoadBalancerContext* context) {
  if (!context) {
    return {nullptr};
  }

  auto cluster = cluster_.lock();
  if (!cluster) {
    return {nullptr};
  }

  // For host lookup, we need to make sure to match the host of any DNS cache
  // insert. Two code points currently do DNS cache insert: the http DFP filter,
  // which inserts for HTTP traffic, and sets port based on the cluster's
  // security level, and the SNI DFP network filter which sets port based on
  // stream metadata, or configuration (which is then added as stream metadata).
  const bool is_secure = cluster->info()
                             ->transportSocketMatcher()
                             .resolve(nullptr, nullptr)
                             .factory_.implementsSecureTransport();
  const uint32_t default_port = is_secure ? 443 : 80;

  const auto* stream_info = context->requestStreamInfo();
  const Router::StringAccessor* dynamic_host_filter_state = nullptr;
  if (stream_info) {
    dynamic_host_filter_state = stream_info->filterState().getDataReadOnly<Router::StringAccessor>(
        DynamicHostFilterStateKey);
  }

  absl::string_view raw_host;
  uint32_t port = default_port;

  if (dynamic_host_filter_state) {
    // Use dynamic host from filter state if available.
    raw_host = dynamic_host_filter_state->asString();

    // Try to get port from filter state first.
    const StreamInfo::UInt32Accessor* dynamic_port_filter_state =
        stream_info->filterState().getDataReadOnly<StreamInfo::UInt32Accessor>(
            DynamicPortFilterStateKey);

    if (dynamic_port_filter_state != nullptr && dynamic_port_filter_state->value() > 0 &&
        dynamic_port_filter_state->value() <= 65535) {
      // Use dynamic port from filter state if available.
      port = dynamic_port_filter_state->value();
    }
    // If no dynamic port is in filter state, we just use the default_port.
  } else if (context->downstreamHeaders()) {
    raw_host = context->downstreamHeaders()->getHostValue();
    // When no filter state is used, we let ``normalizeHostForDfp()`` handle the port parsing.
  } else if (context->downstreamConnection()) {
    raw_host = context->downstreamConnection()->requestedServerName();
  }

  // We always check for dynamic port from filter state, even if the host is not from filter state.
  // This is to maintain the backward compatibility with the existing SNI filter behavior.
  if (stream_info && !dynamic_host_filter_state) {
    const StreamInfo::UInt32Accessor* dynamic_port_filter_state =
        stream_info->filterState().getDataReadOnly<StreamInfo::UInt32Accessor>(
            DynamicPortFilterStateKey);

    if (dynamic_port_filter_state != nullptr && dynamic_port_filter_state->value() > 0 &&
        dynamic_port_filter_state->value() <= 65535) {
      port = dynamic_port_filter_state->value();
    }
  }

  if (raw_host.empty()) {
    ENVOY_LOG(debug, "host empty");
    return {nullptr, "empty_host_header"};
  }

  std::string hostname =
      Common::DynamicForwardProxy::DnsHostInfo::normalizeHostForDfp(raw_host, port);

  if (cluster->enableSubCluster()) {
    return cluster->chooseHost(hostname, context);
  }
  Upstream::HostConstSharedPtr host = findHostByName(hostname);
  bool force_refresh =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.reresolve_if_no_connections") &&
      host && !host->used();
  if (host && !force_refresh) {
    return {host};
  }

  // If the host is not found, the DFP cluster can now do asynchronous lookup.
  Upstream::ResourceAutoIncDecPtr handle = cluster->dns_cache_->canCreateDnsRequest();

  // Return an immediate failure if there's too many requests already.
  if (!handle) {
    return {nullptr, "dns_cache_pending_requests_overflow"};
  }

  // Attempt to load the host from cache. Generally this will result in async
  // resolution so create a DFPHostSelectionHandle to handle this.
  std::unique_ptr<DFPHostSelectionHandle> cancelable = std::make_unique<DFPHostSelectionHandle>(
      context, cluster_, hostname, pending_host_selection_handles_);
  bool is_proxying = isProxying(context->requestStreamInfo());
  auto result = cluster->dns_cache_->loadDnsCacheEntryWithForceRefresh(raw_host, port, is_proxying,
                                                                       force_refresh, *cancelable);
  switch (result.status_) {
  case Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache:
    return cluster->selectHostFromResolvedEntry(hostname, result.host_info_.value_or(nullptr));
  case Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading:
    // Here the DFP kicks off an async lookup. The DFPHostSelectionHandle will
    // call onLoadDnsCacheComplete and onAsyncHostSelection unless the
    // resolution is canceled by the stream.
    cancelable->setHandle(std::move(result.handle_));
    cancelable->setAutoDec(std::move(handle));
    pending_host_selection_handles_.insert(cancelable.get());
    return Upstream::HostSelectionResponse{nullptr, std::move(cancelable)};
  case Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Overflow:
    // In the case of overflow, return immediate failure.
    ENVOY_LOG(debug, "host {} lookup failed due to overflow", hostname);
    break; // fall through
  }
  return {nullptr, "dns_cache_overflow"};
}

Upstream::HostConstSharedPtr Cluster::LoadBalancer::findHostByName(const std::string& host) const {
  if (auto cluster = cluster_.lock()) {
    return cluster->findHostByName(host);
  }
  return nullptr;
}

Upstream::HostSelectionResponse Cluster::selectHostFromResolvedEntry(
    const std::string& host,
    const Common::DynamicForwardProxy::DnsHostInfoSharedPtr& host_info) const {
  if (!host_info) {
    return {nullptr, "no_host"};
  }
  // Proxied hosts are published with a null address; failed resolutions are never published.
  // Use the cluster host map as the sole source of truth rather than checking the address.
  return {findHostByName(host), host_info->details()};
}

Upstream::HostConstSharedPtr Cluster::findHostByName(const std::string& host) const {
  {
    absl::ReaderMutexLock lock{host_map_lock_};
    const auto host_it = host_map_.find(host);
    if (host_it == host_map_.end()) {
      ENVOY_LOG(debug, "host {} not found", host);
      return nullptr;
    } else {
      if (host_it->second.logical_host_->coarseHealth() == Upstream::Host::Health::Unhealthy) {
        ENVOY_LOG(debug, "host {} is unhealthy", host);
        return nullptr;
      }
      host_it->second.shared_host_info_->touch();
      return host_it->second.logical_host_;
    }
  }
}

Cluster::LoadBalancer::~LoadBalancer() {
  // Clean up pending host selection handles to avoid calling back into a destroyed load
  // balancer. Notify each pending callback that host selection was aborted because the load
  // balancer was destroyed.
  while (!pending_host_selection_handles_.empty()) {
    auto handle = *pending_host_selection_handles_.begin();
    handle->cancel();
    handle->context_->onAsyncHostSelection(nullptr, "load_balancer_destroyed");
  }
}

std::optional<Upstream::SelectedPoolAndConnection>
Cluster::LoadBalancer::selectExistingConnection(Upstream::LoadBalancerContext* /*context*/,
                                                const Upstream::Host& host,
                                                std::vector<uint8_t>& hash_key) {
  const std::string& hostname = host.hostname();
  if (hostname.empty()) {
    return std::nullopt;
  }

  LookupKey key = {hash_key, *host.address()};
  auto it = connection_info_map_.find(key);
  if (it == connection_info_map_.end()) {
    return std::nullopt;
  }

  for (auto& info : it->second) {
    Envoy::Ssl::ConnectionInfoConstSharedPtr ssl = info.connection_->ssl();
    ASSERT(ssl);
    for (const std::string& san : ssl->dnsSansPeerCertificate()) {
      if (Extensions::TransportSockets::Tls::Utility::dnsNameMatch(hostname, san)) {
        return Upstream::SelectedPoolAndConnection{*info.pool_, *info.connection_};
      }
    }
  }

  return std::nullopt;
}

OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks>
Cluster::LoadBalancer::lifetimeCallbacks() {
  if (auto cluster = cluster_.lock()) {
    if (!cluster->allowCoalescedConnections()) {
      return {};
    }
    return makeOptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks>(*this);
  }
  return {};
}

void Cluster::LoadBalancer::onConnectionOpen(Envoy::Http::ConnectionPool::Instance& pool,
                                             std::vector<uint8_t>& hash_key,
                                             const Network::Connection& connection) {
  // Only coalesce connections that are over TLS.
  if (!connection.ssl()) {
    return;
  }
  const std::string alpn = connection.nextProtocol();
  if (alpn != Http::Utility::AlpnNames::get().Http2 &&
      alpn != Http::Utility::AlpnNames::get().Http3) {
    // Only coalesce connections for HTTP/2 and HTTP/3.
    return;
  }
  const LookupKey key = {hash_key, *connection.connectionInfoProvider().remoteAddress()};
  ConnectionInfo info = {&pool, &connection};
  connection_info_map_[key].push_back(info);
}

void Cluster::LoadBalancer::onConnectionDraining(Envoy::Http::ConnectionPool::Instance& pool,
                                                 std::vector<uint8_t>& hash_key,
                                                 const Network::Connection& connection) {
  const LookupKey key = {hash_key, *connection.connectionInfoProvider().remoteAddress()};

  std::erase_if(connection_info_map_[key], [&pool, &connection](const ConnectionInfo& info) {
    return (info.pool_ == &pool && info.connection_ == &connection);
  });
}

absl::StatusOr<std::pair<Upstream::ClusterImplBaseSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
ClusterFactory::createClusterWithConfig(
    const envoy::config::cluster::v3::Cluster& cluster,
    const envoy::extensions::clusters::dynamic_forward_proxy::v3::ClusterConfig& proto_config,
    Upstream::ClusterFactoryContext& context) {

  Extensions::Common::DynamicForwardProxy::DnsCacheManagerFactoryImpl cache_manager_factory(
      context.serverFactoryContext());

  envoy::config::cluster::v3::Cluster cluster_config = cluster;
  if (!cluster_config.has_upstream_http_protocol_options()) {
    // This sets defaults which will only apply if using old style http config.
    // They will be a no-op if typed_extension_protocol_options are used for
    // http config.
    cluster_config.mutable_upstream_http_protocol_options()->set_auto_sni(true);
    cluster_config.mutable_upstream_http_protocol_options()->set_auto_san_validation(true);
  }

  Extensions::Common::DynamicForwardProxy::DnsCacheManagerSharedPtr cache_manager =
      cache_manager_factory.get();
  auto dns_cache_or_error = cache_manager->getCache(proto_config.dns_cache_config());
  RETURN_IF_NOT_OK_REF(dns_cache_or_error.status());

  absl::Status creation_status = absl::OkStatus();
  auto new_cluster = std::shared_ptr<Cluster>(
      new Cluster(cluster_config, std::move(dns_cache_or_error.value()), proto_config, context,
                  std::move(cache_manager), creation_status));
  RETURN_IF_NOT_OK(creation_status);

  Extensions::Common::DynamicForwardProxy::DFPClusterStoreFactory cluster_store_factory(
      context.serverFactoryContext().singletonManager());
  cluster_store_factory.get()->save(new_cluster->info()->name(), new_cluster);

  const auto& options = new_cluster->info()->httpProtocolOptions().upstreamHttpProtocolOptions();

  if (!proto_config.allow_insecure_cluster_options()) {
    if (!options.has_value() ||
        (!options.value().auto_sni() || !options.value().auto_san_validation())) {
      return absl::InvalidArgumentError(
          "dynamic_forward_proxy cluster must have auto_sni and auto_san_validation true unless "
          "allow_insecure_cluster_options is set.");
    }
  }
  if (proto_config.has_sub_clusters_config() &&
      proto_config.sub_clusters_config().lb_policy() ==
          envoy::config::cluster::v3::Cluster_LbPolicy::Cluster_LbPolicy_CLUSTER_PROVIDED) {
    return absl::InvalidArgumentError(
        "unsupported lb_policy 'CLUSTER_PROVIDED' in sub_cluster_config");
  }

  auto lb = std::make_unique<Cluster::ThreadAwareLoadBalancer>(new_cluster);
  return std::make_pair(new_cluster, std::move(lb));
}

REGISTER_FACTORY(ClusterFactory, Upstream::ClusterFactory);

} // namespace DynamicForwardProxy
} // namespace Clusters
} // namespace Extensions
} // namespace Envoy
