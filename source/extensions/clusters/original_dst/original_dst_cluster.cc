#include "source/extensions/clusters/original_dst/original_dst_cluster.h"

#include <algorithm>
#include <chrono>
#include <list>
#include <string>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/http/headers.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/base/optimization.h"

namespace Envoy {
namespace Upstream {

OriginalDstClusterHandle::~OriginalDstClusterHandle() {
  std::shared_ptr<OriginalDstCluster> cluster = std::move(cluster_);
  cluster_.reset();
  Event::Dispatcher& dispatcher = cluster->dispatcher_;
  dispatcher.post([cluster = std::move(cluster)]() mutable { cluster.reset(); });
}

OriginalDstCluster::WorkerLocalLoadBalancer::WorkerLocalLoadBalancer(
    const OriginalDstClusterHandleSharedPtr& parent)
    : parent_(parent), cluster_info_(parent->cluster_->info()),
      default_socket_factory_(parent->cluster_->defaultSocketFactory()),
      default_socket_match_stats_(parent->cluster_->defaultSocketMatchStats()),
      http_header_name_(parent->cluster_->httpHeaderName()),
      metadata_key_(parent->cluster_->metadataKey()),
      port_override_(parent->cluster_->portOverride()),
      cleanup_interval_ms_(parent->cluster_->cleanupIntervalMs()) {
  if (Event::Dispatcher* worker_dispatcher = parent_->cluster_->workerDispatcher();
      worker_dispatcher != nullptr) {
    sweep_timer_ = worker_dispatcher->createTimer([this]() { onSweepTimer(); });
    if (sweep_timer_ != nullptr) {
      scheduleSweepTimer();
    }
  }
}

OriginalDstCluster::WorkerLocalLoadBalancer::~WorkerLocalLoadBalancer() {
  if (sweep_timer_ != nullptr) {
    sweep_timer_->disableTimer();
  }
  if (local_cache_.size() > 0 && cluster_info_ != nullptr) {
    cluster_info_->endpointStats().membership_total_.sub(local_cache_.size());
    cluster_info_->endpointStats().membership_healthy_.sub(local_cache_.size());
  }
}

size_t OriginalDstCluster::WorkerLocalLoadBalancer::runIncrementalCleanup(size_t budget) {
  const size_t removed = local_cache_.sweepIdle(budget);
  if (removed > 0) {
    cluster_info_->endpointStats().membership_total_.sub(removed);
    cluster_info_->endpointStats().membership_healthy_.sub(removed);
    cluster_info_->endpointStats().membership_change_.inc();
  }
  return removed;
}

void OriginalDstCluster::WorkerLocalLoadBalancer::onSweepTimer() {
  runIncrementalCleanup(sweep_budget_);
  scheduleSweepTimer();
}

void OriginalDstCluster::WorkerLocalLoadBalancer::scheduleSweepTimer() {
  if (sweep_timer_ == nullptr) {
    return;
  }
  // A pass over the table takes about one cleanup interval. Up to kWorkerLocalSweepBudget hosts
  // are swept in one tick per interval. More hosts are swept in more frequent ticks of
  // kWorkerLocalSweepBudget hosts each, and once the ticks are kWorkerLocalMinSweepTickMs apart
  // the number of hosts per tick grows instead.
  const uint64_t interval_ms = std::max<int64_t>(1, cleanup_interval_ms_.count());
  const uint64_t max_ticks = std::max<uint64_t>(1, interval_ms / kWorkerLocalMinSweepTickMs);
  const uint64_t count = local_cache_.size();
  const uint64_t ticks = std::clamp<uint64_t>(
      (count + kWorkerLocalSweepBudget - 1) / kWorkerLocalSweepBudget, 1, max_ticks);
  sweep_budget_ = std::max(kWorkerLocalSweepBudget, (count + ticks - 1) / ticks);
  sweep_timer_->enableTimer(std::chrono::milliseconds(interval_ms / ticks));
}

HostSelectionResponse
OriginalDstCluster::WorkerLocalLoadBalancer::chooseHost(LoadBalancerContext* context) {
  if (ABSL_PREDICT_FALSE(context == nullptr)) {
    return logMissingDestination();
  }

  // Fast path: request stream-info filter state override (zero refcount on hit).
  if (const auto* req_si = context->requestStreamInfo(); req_si != nullptr) {
    if (const auto* dst = req_si->filterState().getDataReadOnly<Network::AddressObject>(
            OriginalDstClusterFilterStateKey);
        dst != nullptr) {
      if (auto ip = dst->getIp(); ip.has_value()) {
        OriginalDstIpPortKey key;
        if (ABSL_PREDICT_TRUE(OriginalDstIpPortKey::fromAddress(ip.ref(), port_override_, key))) {
          if (HostSharedPtr cached = local_cache_.lookup(key);
              ABSL_PREDICT_TRUE(cached != nullptr)) {
            return {std::move(cached)};
          }
          return createAndInsertHost(key, dst->address());
        }
        return logInvalidAddress(ip.ref());
      }
    }
  }

  return chooseHostFallback(context);
}

HostSelectionResponse
OriginalDstCluster::WorkerLocalLoadBalancer::chooseHostFallback(LoadBalancerContext* context) {
  const Network::Address::Instance* addr = nullptr;
  const Network::AddressObject* filter_obj = nullptr;
  Network::Address::InstanceConstSharedPtr owned_addr;

  const Network::Connection* connection = context->downstreamConnection();
  if (connection != nullptr) {
    if (const auto* dst =
            connection->streamInfo().filterState().getDataReadOnly<Network::AddressObject>(
                OriginalDstClusterFilterStateKey);
        dst != nullptr) {
      if (auto ip = dst->getIp(); ip.has_value()) {
        addr = &ip.ref();
        filter_obj = dst;
      }
    }
  }

  if (addr == nullptr) {
    owned_addr = OriginalDstCluster::metadataOverrideHost(context, metadata_key_, *cluster_info_);
    addr = owned_addr.get();
  }

  if (addr == nullptr) {
    owned_addr =
        OriginalDstCluster::requestOverrideHost(context, http_header_name_, *cluster_info_);
    addr = owned_addr.get();
  }

  bool from_local_address = false;
  if (addr == nullptr && connection != nullptr &&
      connection->connectionInfoProvider().localAddressRestored()) {
    addr = connection->connectionInfoProvider().localAddress().get();
    from_local_address = (addr != nullptr);
  }

  if (addr != nullptr) {
    OriginalDstIpPortKey key;
    if (OriginalDstIpPortKey::fromAddress(*addr, port_override_, key)) {
      if (HostSharedPtr cached = local_cache_.lookup(key); cached != nullptr) {
        return {std::move(cached)};
      }
      Network::Address::InstanceConstSharedPtr dst_host;
      if (filter_obj != nullptr) {
        dst_host = filter_obj->address();
      } else if (from_local_address) {
        dst_host = connection->connectionInfoProvider().localAddress();
      } else {
        dst_host = std::move(owned_addr);
      }
      return createAndInsertHost(key, std::move(dst_host));
    }
    return logInvalidAddress(*addr);
  }

  return logMissingDestination();
}

HostSelectionResponse OriginalDstCluster::WorkerLocalLoadBalancer::createAndInsertHost(
    const OriginalDstIpPortKey& key, Network::Address::InstanceConstSharedPtr dst_host) {
  HostSharedPtr host = OriginalDstHostImpl::create(cluster_info_, std::move(dst_host),
                                                   default_socket_factory_, port_override_);
  if (host != nullptr) {
    default_socket_match_stats_.total_match_count_.inc();
    ENVOY_LOG(debug, "Created host {}.", host->address()->asString());
    local_cache_.insert(key, host);
    cluster_info_->endpointStats().membership_total_.inc();
    cluster_info_->endpointStats().membership_healthy_.inc();
    cluster_info_->endpointStats().membership_change_.inc();
    return {std::move(host)};
  }
  return logMissingDestination();
}

HostSelectionResponse OriginalDstCluster::WorkerLocalLoadBalancer::logInvalidAddress(
    const Network::Address::Instance& addr) {
  ENVOY_LOG(debug, "Failed to create host for {}.", addr.asString());
  return logMissingDestination();
}

HostSelectionResponse OriginalDstCluster::WorkerLocalLoadBalancer::logMissingDestination() {
  ENVOY_LOG(warn, "original_dst_load_balancer: No downstream connection or no original_dst.");
  return {nullptr};
}

HostSelectionResponse OriginalDstCluster::LoadBalancer::chooseHost(LoadBalancerContext* context) {
  if (context) {
    // Check if filter state override is present, if yes use it before anything else.
    Network::Address::InstanceConstSharedPtr dst_host = filterStateOverrideHost(context);

    // Check if override host metadata is present, if yes use it otherwise check the header.
    if (dst_host == nullptr) {
      dst_host = metadataOverrideHost(context);
    }

    // Check if override host header is present, if yes use it otherwise check local address.
    if (dst_host == nullptr) {
      dst_host = requestOverrideHost(context);
    }

    if (dst_host == nullptr) {
      const Network::Connection* connection = context->downstreamConnection();
      // The local address of the downstream connection is the original destination address,
      // if localAddressRestored() returns 'true'.
      if (connection && connection->connectionInfoProvider().localAddressRestored()) {
        dst_host = connection->connectionInfoProvider().localAddress();
      }
    }
    if (dst_host && port_override_.has_value()) {
      dst_host = Network::Utility::getAddressWithPort(*dst_host.get(), port_override_.value());
    }

    if (dst_host) {
      const Network::Address::Instance& dst_addr = *dst_host.get();
      // Check if a host with the destination address is already in the host set.
      auto it = host_map_->find(dst_addr.asString());
      if (it != host_map_->end()) {
        HostConstSharedPtr host = it->second->host_;
        ENVOY_LOG(trace, "Using existing host {} {}.", *host, host->address()->asString());
        it->second->used_ = true;
        return host;
      }
      // Add a new host
      const Network::Address::Ip* dst_ip = dst_addr.ip();
      if (dst_ip) {
        Network::Address::InstanceConstSharedPtr host_ip_port(
            Network::Utility::getAddressWithPort(dst_addr, dst_ip->port()));
        // Create a host we can use immediately.
        auto info = parent_->cluster_->info();
        HostSharedPtr host(std::shared_ptr<HostImpl>(THROW_OR_RETURN_VALUE(
            HostImpl::create(
                info, info->name() + dst_addr.asString(), std::move(host_ip_port), nullptr, nullptr,
                1, std::make_shared<envoy::config::core::v3::Locality>(),
                envoy::config::endpoint::v3::Endpoint::HealthCheckConfig().default_instance(), 0,
                envoy::config::core::v3::UNKNOWN),
            std::unique_ptr<HostImpl>)));
        ENVOY_LOG(debug, "Created host {} {}.", *host, host->address()->asString());

        // Tell the cluster about the new host
        // lambda cannot capture a member by value.
        std::weak_ptr<OriginalDstClusterHandle> post_parent = parent_;
        parent_->cluster_->dispatcher_.post([post_parent, host]() mutable {
          // The main cluster may have disappeared while this post was queued.
          if (std::shared_ptr<OriginalDstClusterHandle> parent = post_parent.lock()) {
            parent->cluster_->addHost(host);
          }
        });
        return {host};
      } else {
        ENVOY_LOG(debug, "Failed to create host for {}.", dst_addr.asString());
      }
    }
  }
  // TODO(ramaraochavali): add a stat and move this log line to debug.
  ENVOY_LOG(warn, "original_dst_load_balancer: No downstream connection or no original_dst.");
  return {nullptr};
}

Network::Address::InstanceConstSharedPtr
OriginalDstCluster::LoadBalancer::filterStateOverrideHost(LoadBalancerContext* context) {
  const auto streamInfos = {
      const_cast<const StreamInfo::StreamInfo*>(context->requestStreamInfo()),
      context->downstreamConnection() ? &context->downstreamConnection()->streamInfo() : nullptr};
  for (const auto streamInfo : streamInfos) {
    if (streamInfo == nullptr) {
      continue;
    }
    const auto* dst_address = streamInfo->filterState().getDataReadOnly<Network::AddressObject>(
        OriginalDstClusterFilterStateKey);
    if (dst_address) {
      return dst_address->address();
    }
  }
  return nullptr;
}

Network::Address::InstanceConstSharedPtr OriginalDstCluster::requestOverrideHost(
    LoadBalancerContext* context, const std::optional<Http::LowerCaseString>& http_header_name,
    const ClusterInfo& cluster_info) {
  if (!http_header_name.has_value()) {
    return nullptr;
  }
  const Http::HeaderMap* downstream_headers = context->downstreamHeaders();
  if (!downstream_headers) {
    return nullptr;
  }
  Http::HeaderMap::GetResult override_header = downstream_headers->get(*http_header_name);
  if (override_header.empty()) {
    return nullptr;
  }
  // This is an implicitly untrusted header, so per the API documentation only the first
  // value is used.
  const std::string request_override_host(override_header[0]->value().getStringView());
  Network::Address::InstanceConstSharedPtr request_host =
      Network::Utility::parseInternetAddressAndPortNoThrow(request_override_host, false);
  if (request_host == nullptr) {
    ENVOY_LOG(debug, "original_dst_load_balancer: invalid override header value. {}",
              request_override_host);
    cluster_info.trafficStats()->original_dst_host_invalid_.inc();
    return nullptr;
  }
  ENVOY_LOG(debug, "Using request override host {}.", request_override_host);
  return request_host;
}

Network::Address::InstanceConstSharedPtr
OriginalDstCluster::metadataOverrideHost(LoadBalancerContext* context,
                                         const std::optional<Config::MetadataKey>& metadata_key,
                                         const ClusterInfo& cluster_info) {
  if (!metadata_key.has_value()) {
    return nullptr;
  }
  const auto streamInfos = {
      const_cast<const StreamInfo::StreamInfo*>(context->requestStreamInfo()),
      context->downstreamConnection() ? &context->downstreamConnection()->streamInfo() : nullptr};
  const Protobuf::Value* value = nullptr;
  for (const auto streamInfo : streamInfos) {
    if (streamInfo == nullptr) {
      continue;
    }
    const auto& metadata = streamInfo->dynamicMetadata();
    value = &Config::Metadata::metadataValue(&metadata, metadata_key.value());
    // Path can refer to a list, in which case we extract the first element.
    if (value->kind_case() == Protobuf::Value::kListValue) {
      const auto& values = value->list_value().values();
      if (!values.empty()) {
        value = &(values[0]);
      }
    }
    if (value->kind_case() == Protobuf::Value::kStringValue) {
      break;
    }
  }
  if (value == nullptr || value->kind_case() != Protobuf::Value::kStringValue) {
    return nullptr;
  }
  const std::string& metadata_override_host = value->string_value();
  Network::Address::InstanceConstSharedPtr metadata_host =
      Network::Utility::parseInternetAddressAndPortNoThrow(metadata_override_host, false);
  if (metadata_host == nullptr) {
    ENVOY_LOG(debug, "original_dst_load_balancer: invalid override metadata value. {}",
              metadata_override_host);
    cluster_info.trafficStats()->original_dst_host_invalid_.inc();
    return nullptr;
  }
  ENVOY_LOG(debug, "Using metadata override host {}.", metadata_override_host);
  return metadata_host;
}

Event::Dispatcher* OriginalDstCluster::workerDispatcher() const {
  if (worker_dispatcher_slot_ == nullptr) {
    return nullptr;
  }
  OptRef<WorkerDispatcherSlot> slot = worker_dispatcher_slot_->get();
  return slot.has_value() ? &slot->dispatcher_ : nullptr;
}

OriginalDstCluster::OriginalDstCluster(
    const envoy::config::cluster::v3::Cluster& config,
    const envoy::extensions::clusters::original_dst::v3::OriginalDstCluster& original_dst_config,
    ClusterFactoryContext& context, absl::Status& creation_status)
    : ClusterImplBase(config, context, creation_status),
      dispatcher_(context.serverFactoryContext().mainThreadDispatcher()),
      cleanup_interval_ms_(
          std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(config, cleanup_interval, 5000))),
      host_map_(std::make_shared<HostMultiMap>()) {
  if (!creation_status.ok()) {
    return;
  }
  if (original_dst_config.use_http_header()) {
    http_header_name_ = original_dst_config.http_header_name().empty()
                            ? Http::Headers::get().EnvoyOriginalDstHost
                            : Http::LowerCaseString(original_dst_config.http_header_name());
  }
  if (original_dst_config.has_metadata_key()) {
    metadata_key_ = Config::MetadataKey(original_dst_config.metadata_key());
  }
  if (original_dst_config.has_upstream_port_override()) {
    port_override_ = original_dst_config.upstream_port_override().value();
  }
  if (original_dst_config.has_worker_local_host_cache()) {
    worker_local_host_cache_ = true;
    const auto match = info_->transportSocketMatcher().resolve(nullptr, nullptr);
    default_socket_factory_ = &match.factory_;
    default_socket_match_stats_ = &match.stats_;
    if (!context.serverFactoryContext().threadLocal().isShutdown()) {
      worker_dispatcher_slot_ = ThreadLocal::TypedSlot<WorkerDispatcherSlot>::makeUnique(
          context.serverFactoryContext().threadLocal());
      worker_dispatcher_slot_->set([](Event::Dispatcher& dispatcher) {
        return std::make_shared<WorkerDispatcherSlot>(dispatcher);
      });
    }
  } else {
    cleanup_timer_ = dispatcher_.createTimer([this]() -> void { cleanup(); });
    cleanup_timer_->enableTimer(cleanup_interval_ms_);
  }
}

void OriginalDstCluster::addHost(HostSharedPtr& host) {
  std::string address = host->address()->asString();
  HostMultiMapSharedPtr new_host_map = std::make_shared<HostMultiMap>(*getCurrentHostMap());
  auto it = new_host_map->find(address);
  if (it != new_host_map->end()) {
    // If the entry already exists, that means the worker that posted this host
    // had a stale host map. Because the host is potentially in that worker's
    // connection pools, we save the host in the host map hosts_ list and the
    // cluster priority set. Subsequently, the entire hosts_ list and the
    // primary host are removed collectively, once no longer in use.
    it->second->hosts_.push_back(host);
  } else {
    // The first worker that creates a host for the address defines the primary
    // host structure.
    new_host_map->emplace(address, std::make_shared<HostsForAddress>(host));
  }
  ENVOY_LOG(debug, "addHost() adding {} {}.", *host, address);
  setHostMap(new_host_map);

  // Given the current config, only EDS clusters support multiple priorities.
  ASSERT(priority_set_.hostSetsPerPriority().size() == 1);
  const auto& first_host_set = priority_set_.getOrCreateHostSet(0);
  HostVectorSharedPtr all_hosts(new HostVector(first_host_set.hosts()));
  all_hosts->emplace_back(host);
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.skip_partition_original_dst_hosts")) {
    // OriginalDstCluster::LoadBalancer selects the exact destination address from host_map_ and
    // does not consult HostSet health partitions. Preserve all hosts in healthy_hosts so that host
    // set updates expose the complete routable destination set.
    auto healthy_hosts = std::make_shared<HealthyHostVector>(*all_hosts);
    auto degraded_hosts = std::make_shared<DegradedHostVector>();
    auto excluded_hosts = std::make_shared<ExcludedHostVector>();
    priority_set_.updateHosts(
        0,
        HostSetImpl::updateHostsParams(std::move(all_hosts), HostsPerLocalityImpl::empty(),
                                       std::move(healthy_hosts), HostsPerLocalityImpl::empty(),
                                       std::move(degraded_hosts), HostsPerLocalityImpl::empty(),
                                       std::move(excluded_hosts), HostsPerLocalityImpl::empty()),
        {}, {std::move(host)}, {}, std::nullopt, std::nullopt);
  } else {
    priority_set_.updateHosts(0,
                              HostSetImpl::partitionHosts(all_hosts, HostsPerLocalityImpl::empty()),
                              {}, {std::move(host)}, {}, std::nullopt, std::nullopt);
  }
}

void OriginalDstCluster::cleanup() {
  HostVectorSharedPtr keeping_hosts(new HostVector);
  HostVector to_be_removed;
  absl::flat_hash_set<absl::string_view> removed_addresses;
  auto host_map = getCurrentHostMap();
  if (!host_map->empty()) {
    ENVOY_LOG(trace, "Cleaning up stale original dst hosts.");
    for (const auto& [addr, hosts] : *host_map) {
      // Address is kept in the cluster if either of the two things happen:
      // 1) a host has been recently selected for the address; 2) none of the
      // hosts are currently in any of the connection pools.
      // The set of hosts for a single address are treated as a unit.
      //
      // Using the used_ bit is preserved for backwards compatibility and to
      // add a delay between load balancers choosing a host and grabbing a
      // handle on the host. This prevents the following interleaving:
      //
      // 1) worker 1: pools release host h
      // 2) worker 1: auto h = lb.chooseHost(&ctx);
      // 3) main: cleanup() // deletes h because h is not used by the pools
      // 4) worker 1: auto handle = h.acquireHandle();
      //
      // Because the duration between steps 2) and 4) is O(instructions), step
      // 3) will not delete h since it takes at least one cleanup_interval for
      // the host to set used_ bit for h to false.
      bool keep = false;
      if (hosts->used_) {
        keep = true;
        hosts->used_ = false; // Mark to be removed during the next round.
      } else {
        // Check that all hosts (first, as well as others that may have been added concurrently)
        // are not in use by any connection pool.
        if (hosts->host_->used()) {
          keep = true;
        } else {
          for (const auto& host : hosts->hosts_) {
            if (host->used()) {
              keep = true;
              break;
            }
          }
        }
      }
      if (keep) {
        ENVOY_LOG(trace, "Keeping active address {}.", addr);
        keeping_hosts->emplace_back(hosts->host_);
        if (!hosts->hosts_.empty()) {
          keeping_hosts->insert(keeping_hosts->end(), hosts->hosts_.begin(), hosts->hosts_.end());
        }
      } else {
        ENVOY_LOG(trace, "Removing stale address {}.", addr);
        removed_addresses.insert(addr);
        to_be_removed.emplace_back(hosts->host_);
        if (!hosts->hosts_.empty()) {
          to_be_removed.insert(to_be_removed.end(), hosts->hosts_.begin(), hosts->hosts_.end());
        }
      }
    }
  }
  if (!to_be_removed.empty()) {
    HostMultiMapSharedPtr new_host_map = std::make_shared<HostMultiMap>(*host_map);
    for (const auto& addr : removed_addresses) {
      new_host_map->erase(addr);
    }
    setHostMap(new_host_map);
    if (Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.skip_partition_original_dst_hosts")) {
      // OriginalDstCluster::LoadBalancer selects the exact destination address from host_map_ and
      // does not consult HostSet health partitions. Preserve all hosts in healthy_hosts so that
      // host set updates expose the complete routable destination set.
      auto healthy_hosts = std::make_shared<HealthyHostVector>(*keeping_hosts);
      auto degraded_hosts = std::make_shared<DegradedHostVector>();
      auto excluded_hosts = std::make_shared<ExcludedHostVector>();
      priority_set_.updateHosts(
          0,
          HostSetImpl::updateHostsParams(std::move(keeping_hosts), HostsPerLocalityImpl::empty(),
                                         std::move(healthy_hosts), HostsPerLocalityImpl::empty(),
                                         std::move(degraded_hosts), HostsPerLocalityImpl::empty(),
                                         std::move(excluded_hosts), HostsPerLocalityImpl::empty()),
          {}, {}, to_be_removed, false, std::nullopt);
    } else {
      priority_set_.updateHosts(
          0, HostSetImpl::partitionHosts(keeping_hosts, HostsPerLocalityImpl::empty()), {}, {},
          to_be_removed, false, std::nullopt);
    }
  }

  cleanup_timer_->enableTimer(cleanup_interval_ms_);
}

absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
OriginalDstClusterFactory::createClusterImpl(const envoy::config::cluster::v3::Cluster& cluster,
                                             ClusterFactoryContext& context) {
  if (cluster.lb_policy() != envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED) {
    const std::string cluster_type =
        cluster.has_cluster_type()
            ? cluster.cluster_type().name()
            : envoy::config::cluster::v3::Cluster::DiscoveryType_Name(cluster.type());
    return absl::InvalidArgumentError(fmt::format(
        "cluster: LB policy {} is not valid for Cluster type {}. Only "
        "'CLUSTER_PROVIDED' is allowed with cluster type 'ORIGINAL_DST'",
        envoy::config::cluster::v3::Cluster::LbPolicy_Name(cluster.lb_policy()), cluster_type));
  }

  if (cluster.has_load_assignment()) {
    return absl::InvalidArgumentError(
        "ORIGINAL_DST clusters must have no load assignment configured");
  }

  envoy::extensions::clusters::original_dst::v3::OriginalDstCluster proto_config;
  if (cluster.has_cluster_type()) {
    // New path: deserialize from cluster_type.typed_config.
    RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        cluster.cluster_type().typed_config(), context.messageValidationVisitor(), proto_config));
    MessageUtil::validate(proto_config, context.messageValidationVisitor());
  } else if (cluster.has_original_dst_lb_config()) {
    // Legacy path: convert original_dst_lb_config to the new proto.
    const auto& lb_config = cluster.original_dst_lb_config();
    proto_config.set_use_http_header(lb_config.use_http_header());
    proto_config.set_http_header_name(lb_config.http_header_name());
    if (lb_config.has_upstream_port_override()) {
      proto_config.mutable_upstream_port_override()->set_value(
          lb_config.upstream_port_override().value());
    }
    if (lb_config.has_metadata_key()) {
      *proto_config.mutable_metadata_key() = lb_config.metadata_key();
    }
  }

  return createClusterWithConfig(cluster, proto_config, context);
}

absl::StatusOr<std::pair<ClusterImplBaseSharedPtr, ThreadAwareLoadBalancerPtr>>
OriginalDstClusterFactory::createClusterWithConfig(
    const envoy::config::cluster::v3::Cluster& cluster,
    const envoy::extensions::clusters::original_dst::v3::OriginalDstCluster& proto_config,
    ClusterFactoryContext& context) {
  if (!proto_config.use_http_header() && !proto_config.http_header_name().empty()) {
    return absl::InvalidArgumentError(fmt::format(
        "ORIGINAL_DST cluster: invalid config http_header_name={} and use_http_header is "
        "false. Set use_http_header to true if http_header_name is desired.",
        proto_config.http_header_name()));
  }
  if (proto_config.has_worker_local_host_cache()) {
    if (!cluster.health_checks().empty()) {
      return absl::InvalidArgumentError(
          "ORIGINAL_DST cluster with worker_local_host_cache does not support health_checks");
    }
    if (cluster.has_outlier_detection()) {
      return absl::InvalidArgumentError(
          "ORIGINAL_DST cluster with worker_local_host_cache does not support outlier_detection");
    }
    if (cluster.track_cluster_stats().per_endpoint_stats()) {
      return absl::InvalidArgumentError(
          "ORIGINAL_DST cluster with worker_local_host_cache does not support "
          "track_cluster_stats.per_endpoint_stats");
    }
  }

  absl::Status creation_status = absl::OkStatus();
  auto new_cluster = std::shared_ptr<OriginalDstCluster>(
      new OriginalDstCluster(cluster, proto_config, context, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  auto lb = std::make_unique<OriginalDstCluster::ThreadAwareLoadBalancer>(
      std::make_shared<OriginalDstClusterHandle>(new_cluster));
  return std::make_pair(new_cluster, std::move(lb));
}

/**
 * Static registration for the original dst cluster factory. @see RegisterFactory.
 */
REGISTER_FACTORY(OriginalDstClusterFactory, ClusterFactory);

class OriginalDstClusterFilterStateFactory : public Network::BaseAddressObjectFactory {
public:
  std::string name() const override { return std::string(OriginalDstClusterFilterStateKey); }
};

REGISTER_FACTORY(OriginalDstClusterFilterStateFactory, StreamInfo::FilterState::ObjectFactory);

} // namespace Upstream
} // namespace Envoy
