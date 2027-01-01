#include "source/extensions/clusters/reverse_connection/reverse_connection.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <list>
#include <optional>
#include <string>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/http/conn_pool.h"
#include "envoy/upstream/cluster_manager.h"
#include "envoy/upstream/thread_local_cluster.h"

#include "source/common/common/fmt.h"
#include "source/common/config/utility.h"
#include "source/common/formatter/builtin_command_parser_factory_helper.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/network/address_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/stats/symbol_table.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace ReverseConnection {

namespace BootstrapReverseConnection = Envoy::Extensions::Bootstrap::ReverseConnection;

namespace {

using Thresholds =
    Protobuf::RepeatedPtrField<envoy::config::cluster::v3::CircuitBreakers::Thresholds>;

// The default-priority entry the resource manager reads, which is the first one.
const envoy::config::cluster::v3::CircuitBreakers::Thresholds*
defaultPriorityThresholds(const Thresholds& thresholds) {
  for (const auto& threshold : thresholds) {
    if (threshold.priority() == envoy::config::core::v3::DEFAULT) {
      return &threshold;
    }
  }
  return nullptr;
}

bool hasRatioOtherThanOne(bool has_ratio, const Protobuf::DoubleValue& ratio) {
  return has_ratio && ratio.value() != 1.0;
}

absl::Status refuseOnboarding(const envoy::config::cluster::v3::Cluster& cluster,
                              absl::string_view reason) {
  return absl::InvalidArgumentError(fmt::format(
      "reverse connection cluster '{}' sets onboarding, so it {}", cluster.name(), reason));
}

} // namespace

Upstream::HostSelectionResponse
RevConCluster::LoadBalancer::chooseHost(Upstream::LoadBalancerContext* context) {
  if (context == nullptr) {
    ENVOY_LOG(error, "reverse_connection: chooseHost called with null context");
    return {nullptr};
  }

  if (context->requestStreamInfo() == nullptr && context->downstreamConnection() == nullptr) {
    ENVOY_LOG(error, "reverse_connection: chooseHost called without downstream connection or "
                     "stream info");
    return {nullptr};
  }

  // Use request stream info if available, otherwise fall back to connection stream info.
  const StreamInfo::StreamInfo& stream_info = context->requestStreamInfo()
                                                  ? *context->requestStreamInfo()
                                                  : context->downstreamConnection()->streamInfo();

  const Envoy::Formatter::Context formatter_context{
      context->downstreamHeaders(),     nullptr /* response_headers */,
      nullptr /* response_trailers */,  "" /* local_reply_body */,
      AccessLog::AccessLogType::NotSet, nullptr /* active_span */};

  if (context->downstreamHeaders() == nullptr) {
    ENVOY_LOG(debug,
              "reverse_connection: missing downstream headers; host_id_formatter will only be "
              "valid if it is a constant.");
  }

  const std::string host_id = parent_->host_id_formatter_->format(formatter_context, stream_info);

  // Treat "-" (formatter default for missing) as empty as well.
  if (host_id.empty() || host_id == "-") {
    ENVOY_LOG(error, "reverse_connection: host_id formatter returned empty value.");
    return {nullptr};
  }

  // Check if tenant isolation is enabled and tenant_id_formatter is configured.
  std::string final_host_id = host_id;
  auto* socket_manager = parent_->getUpstreamSocketManager();
  if (socket_manager != nullptr && socket_manager->tenantIsolationEnabled()) {
    // When tenant isolation is enabled, tenant_id_formatter must be configured.
    if (parent_->tenant_id_formatter_ == nullptr) {
      ENVOY_LOG(error,
                "reverse_connection: tenant isolation is enabled but tenant_id_format is not "
                "configured. tenant_id_format is required when tenant isolation is enabled.");
      return {nullptr};
    }
    // Format tenant identifier.
    const std::string tenant_id =
        parent_->tenant_id_formatter_->format(formatter_context, stream_info);

    // Treat "-" (formatter default for missing) as empty as well.
    if (!tenant_id.empty() && tenant_id != "-") {
      // Concatenate tenant_id and host_id using the utility function.
      final_host_id =
          BootstrapReverseConnection::ReverseConnectionUtility::buildTenantScopedIdentifier(
              tenant_id, host_id);
      ENVOY_LOG(debug,
                "reverse_connection: tenant isolation enabled, using tenant-scoped identifier: {}",
                final_host_id);
    } else {
      // When tenant isolation is enabled, tenant_id must be derivable.
      ENVOY_LOG(error,
                "reverse_connection: tenant isolation enabled but tenant_id cannot be inferred "
                "(formatter returned empty value)");
      return {nullptr};
    }
  }

  ENVOY_LOG(debug, "reverse_connection: using host identifier: {}", final_host_id);

  bool post_add_pending_hosts = false;
  auto response = parent_->checkAndCreateHost(final_host_id, post_add_pending_hosts);

  if (post_add_pending_hosts) {
    postAddPendingHosts();
  }

  return response;
}

BootstrapReverseConnection::TunnelOnboardingResult
RevConCluster::LoadBalancer::onboardTunnel(const std::string& node_id) {
  bool post_add_pending_hosts = false;
  const auto result = parent_->onboardTunnel(node_id, post_add_pending_hosts);
  if (post_add_pending_hosts) {
    postAddPendingHosts();
  }
  return result;
}

void RevConCluster::LoadBalancer::postAddPendingHosts() {
  std::weak_ptr<RevConCluster> weak_parent = parent_;
  parent_->dispatcher_.post([weak_parent]() {
    if (auto parent = weak_parent.lock()) {
      parent->addPendingHosts();
    }
  });
}

Upstream::HostSelectionResponse RevConCluster::checkAndCreateHost(absl::string_view host_id,
                                                                  bool& post_add_pending_hosts) {
  post_add_pending_hosts = false;
  // Get the SocketManager to resolve cluster ID to node ID.
  // The bootstrap extension is validated during cluster creation, and TLS is initialized before
  // request handling, so socket_manager should always be available.
  auto* socket_manager = getUpstreamSocketManager();
  ASSERT(socket_manager != nullptr, "Socket manager should be initialized before request handling");

  // Use SocketManager to resolve the key to a node ID.
  std::string node_id = socket_manager->getNodeWithSocket(std::string(host_id));
  ENVOY_LOG(debug, "reverse_connection: resolved key '{}' to node: '{}'", host_id, node_id);
  if (node_id.empty()) {
    upstream_rq_all_tunnels_draining_->inc();
    return {nullptr};
  }

  {
    absl::ReaderMutexLock rlock(host_map_lock_);
    // Check if node_id is already present in host_map_ or not. This ensures,
    // that envoy reuses a conn_pool_container for an endpoint.
    if (Upstream::HostSharedPtr host = findHost(node_id); host != nullptr) {
      ENVOY_LOG(debug, "reverse_connection: reusing existing host for {}.", node_id);
      return {std::move(host)};
    }
  }

  absl::WriterMutexLock wlock(host_map_lock_);

  // Re-check under writer lock to avoid duplicate creation under contention.
  if (Upstream::HostSharedPtr host = findHost(node_id); host != nullptr) {
    ENVOY_LOG(debug, "reverse_connection: host already created for {} during contention.", node_id);
    return {std::move(host)};
  }
  return {createHost(node_id, *socket_manager, post_add_pending_hosts)};
}

Upstream::HostSharedPtr RevConCluster::findHost(absl::string_view node_id) {
  auto host_itr = host_map_.find(node_id);
  if (host_itr == host_map_.end()) {
    return nullptr;
  }
  HostEntry& entry = host_itr->second;
  // Store only when the bit is clear, so requests to one node write the entry once per round.
  if (!entry.chosen_.load(std::memory_order_relaxed)) {
    entry.chosen_.store(true, std::memory_order_relaxed);
  }
  return entry.host_;
}

Upstream::HostSharedPtr
RevConCluster::createHost(const std::string& node_id,
                          BootstrapReverseConnection::UpstreamSocketManager& socket_manager,
                          bool& post_add_pending_hosts) {
  // Create a custom address that uses the UpstreamReverseSocketInterface.
  Network::Address::InstanceConstSharedPtr host_address(
      std::make_shared<UpstreamReverseConnectionAddress>(node_id));

  // Hostname "[tenant:]cluster:node" matches the synthetic admin endpoint, so /clusters shows
  // the spoke cluster.
  const std::string cluster_id = socket_manager.getClusterForNode(node_id);
  auto host_result = Upstream::HostImpl::create(
      info(),
      BootstrapReverseConnection::ReverseConnectionUtility::buildClusterScopedIdentifier(
          node_id, cluster_id),
      std::move(host_address), nullptr /* endpoint_metadata */, nullptr /* locality_metadata */,
      1 /* initial_weight */, std::make_shared<const envoy::config::core::v3::Locality>(),
      envoy::config::endpoint::v3::Endpoint::HealthCheckConfig().default_instance(),
      0 /* priority */, envoy::config::core::v3::UNKNOWN);

  // Convert unique_ptr to shared_ptr.
  Upstream::HostSharedPtr host(std::move(host_result.value()));
  ENVOY_LOG(trace, "reverse_connection: created HostImpl {} for {}.", *host, node_id);

  host_map_.try_emplace(node_id, host);
  pending_hosts_.push_back(host);
  post_add_pending_hosts = pending_hosts_.size() == 1;
  return host;
}

BootstrapReverseConnection::TunnelOnboardingResult
RevConCluster::onboardTunnel(const std::string& node_id, bool& post_add_pending_hosts) {
  using BootstrapReverseConnection::TunnelOnboardingResult;
  post_add_pending_hosts = false;
  if (!onboarding_) {
    return TunnelOnboardingResult::NotEnabled;
  }
  // Only a socket manager's onboardSocket() hands a tunnel over. Without its armed slot the
  // pool's connect would take the node's oldest parked socket, unchecked.
  BootstrapReverseConnection::UpstreamSocketManager* socket_manager = localSocketManager();
  if (socket_manager == nullptr || !socket_manager->onboardingSlotArmed()) {
    return TunnelOnboardingResult::NotParked;
  }
  Upstream::ThreadLocalCluster* thread_local_cluster =
      cluster_manager_.getThreadLocalCluster(info()->name());
  // A cluster that replaced this one under the same name has its own hosts, pools and bounds.
  if (thread_local_cluster == nullptr || thread_local_cluster->info() != info()) {
    ENVOY_LOG(debug,
              "reverse_connection: this worker has no cluster {} or holds a replacement of it; "
              "not onboarding node {}.",
              info()->name(), node_id);
    return TunnelOnboardingResult::PoolUnavailable;
  }
  constexpr Upstream::ResourcePriority priority = Upstream::ResourcePriority::Default;
  Upstream::ResourceManager& resources = info()->resourceManager(priority);
  // The factory refuses max_connection_pools at load, but a runtime override can set one, and the
  // limit evicts the pool this call fills.
  if (resources.connectionPools().max() != std::numeric_limits<uint64_t>::max()) {
    ENVOY_LOG(debug,
              "reverse_connection: cluster {} has a runtime max_connection_pools; not onboarding "
              "node {}.",
              info()->name(), node_id);
    return TunnelOnboardingResult::PoolUnavailable;
  }

  Upstream::HostSharedPtr host;
  {
    absl::WriterMutexLock wlock(host_map_lock_);
    host = findHost(node_id);
    if (host == nullptr || !host_map_.find(node_id)->second.onboarding_counted_) {
      if (!resources.connections().canCreate()) {
        return TunnelOnboardingResult::Overflow;
      }
      if (onboarded_hosts_ >= resources.connections().max()) {
        return TunnelOnboardingResult::HostLimit;
      }
      // No worker holds a new host until the main thread adds it, below.
      if (host == nullptr) {
        createHost(node_id, *socket_manager, post_add_pending_hosts);
        return TunnelOnboardingResult::HostPending;
      }
    }
    HostEntry& entry = host_map_.find(node_id)->second;
    if (!entry.onboarding_counted_) {
      entry.onboarding_counted_ = true;
      ++onboarded_hosts_;
    }
    ++entry.onboardings_in_flight_;
  }

  // Destroying a worker's cluster drains the pools of the hosts in that worker's own priority set
  // alone, which gets a host only from the main thread, and not at all once the cluster has left
  // the cluster manager. So a pool opened for a host the set lacks would outlive a cluster update.
  // The scan reads only this worker's state, so it runs outside the lock.
  const auto& worker_host_sets = thread_local_cluster->prioritySet().hostSetsPerPriority();
  const bool worker_holds_host =
      !worker_host_sets.empty() &&
      std::find(worker_host_sets[0]->hosts().begin(), worker_host_sets[0]->hosts().end(), host) !=
          worker_host_sets[0]->hosts().end();
  TunnelOnboardingResult result = worker_holds_host
                                      ? openIdleConnection(*thread_local_cluster, host)
                                      : TunnelOnboardingResult::HostPending;
  // A connection the pool opened without the slotted socket fails its connect.
  if (result == TunnelOnboardingResult::Onboarded && !socket_manager->onboardingSlotTaken()) {
    result = TunnelOnboardingResult::ConnectFailed;
  }

  absl::WriterMutexLock wlock(host_map_lock_);
  // cleanup() may have removed the host meanwhile, and a request or another call made a new one.
  auto host_itr = host_map_.find(node_id);
  if (host_itr != host_map_.end() && host_itr->second.host_ == host) {
    HostEntry& entry = host_itr->second;
    --entry.onboardings_in_flight_;
    if (result == TunnelOnboardingResult::Onboarded) {
      entry.onboarded_ = true;
    }
    // Give the count back only when no call for this host has opened a connection or still may.
    if (entry.onboarding_counted_ && !entry.onboarded_ && entry.onboardings_in_flight_ == 0) {
      entry.onboarding_counted_ = false;
      --onboarded_hosts_;
    }
  }
  return result;
}

BootstrapReverseConnection::UpstreamSocketManager* RevConCluster::localSocketManager() const {
  const auto* acceptor = dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(
      Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface"));
  auto* registry = acceptor != nullptr ? acceptor->getLocalRegistry() : nullptr;
  return registry != nullptr ? registry->socketManager() : nullptr;
}

BootstrapReverseConnection::TunnelOnboardingResult
RevConCluster::openIdleConnection(Upstream::ThreadLocalCluster& thread_local_cluster,
                                  const Upstream::HostSharedPtr& host) {
  using BootstrapReverseConnection::TunnelOnboardingResult;
  constexpr Upstream::ResourcePriority priority = Upstream::ResourcePriority::Default;
  if (!host->canCreateConnection(priority)) {
    return TunnelOnboardingResult::Overflow;
  }
  // Fetched for this call alone, since fetching another pool for the host can destroy this one.
  // With no load balancer context the pool key is the one a request with no socket or transport
  // socket options uses.
  auto pool = thread_local_cluster.httpConnPool(host, priority, std::nullopt, nullptr);
  if (!pool.has_value()) {
    ENVOY_LOG(debug, "reverse_connection: no pool for host {}; not onboarding it.",
              host->hostname());
    return TunnelOnboardingResult::PoolUnavailable;
  }
  const Http::ConnectionPool::OpenIdleConnectionResult opened = pool->openIdleConnection();
  // A refusal leaves the pool this call may have created, and the pool's container holds a handle
  // on the host, so cleanup() would never remove it. Deleting an empty pool releases the handle,
  // and leaves a pool that serves connections alone.
  if (opened != Http::ConnectionPool::OpenIdleConnectionResult::Opened && pool->isIdle()) {
    pool->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  }
  switch (opened) {
  case Http::ConnectionPool::OpenIdleConnectionResult::Opened:
    return TunnelOnboardingResult::Onboarded;
  case Http::ConnectionPool::OpenIdleConnectionResult::Overflow:
    return TunnelOnboardingResult::Overflow;
  case Http::ConnectionPool::OpenIdleConnectionResult::LoadShed:
    return TunnelOnboardingResult::LoadShed;
  case Http::ConnectionPool::OpenIdleConnectionResult::ConnectionFailure:
    return TunnelOnboardingResult::ConnectFailed;
  case Http::ConnectionPool::OpenIdleConnectionResult::NotSupported:
  case Http::ConnectionPool::OpenIdleConnectionResult::Draining:
    ENVOY_LOG(debug, "reverse_connection: the pool of host {} is draining or not HTTP/2 only.",
              host->hostname());
    return TunnelOnboardingResult::PoolUnavailable;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

void RevConCluster::addPendingHosts() {
  Upstream::HostVector hosts_added;
  {
    absl::WriterMutexLock wlock(host_map_lock_);
    hosts_added.swap(pending_hosts_);
  }
  // cleanup() adds the queued hosts itself when it runs first.
  if (hosts_added.empty()) {
    return;
  }

  const auto& current_hosts = priority_set_.getOrCreateHostSet(0).hosts();
  auto all_hosts = std::make_shared<Upstream::HostVector>();
  all_hosts->reserve(current_hosts.size() + hosts_added.size());
  all_hosts->insert(all_hosts->end(), current_hosts.begin(), current_hosts.end());
  all_hosts->insert(all_hosts->end(), hosts_added.begin(), hosts_added.end());
  ENVOY_LOG(debug, "reverse_connection: adding {} hosts to priority set, total hosts: {}",
            hosts_added.size(), all_hosts->size());
  priority_set_.updateHosts(
      0, Upstream::HostSetImpl::partitionHosts(all_hosts, Upstream::HostsPerLocalityImpl::empty()),
      {}, hosts_added, {}, std::nullopt, std::nullopt);
}

void RevConCluster::cleanup() {
  Upstream::HostVector hosts_added;
  Upstream::HostVector to_be_removed;
  auto keeping_hosts = std::make_shared<Upstream::HostVector>();

  {
    absl::WriterMutexLock wlock(host_map_lock_);
    // Queued hosts join this update, since the rebuilt host vector below holds every host in
    // host_map_ and the queued add then finds nothing to add. A queued host still has its chosen_
    // bit set, since only this function clears it and it empties the queue first, so this scan
    // keeps every host it adds.
    hosts_added.swap(pending_hosts_);

    for (auto iter = host_map_.begin(); iter != host_map_.end();) {
      HostEntry& entry = iter->second;
      if (!entry.chosen_.exchange(false, std::memory_order_relaxed) && !entry.host_->used()) {
        ENVOY_LOG(debug, "Removing stale host: {}", *entry.host_);
        if (entry.onboarding_counted_) {
          --onboarded_hosts_;
        }
        to_be_removed.push_back(entry.host_);
        host_map_.erase(iter++);
      } else {
        keeping_hosts->push_back(entry.host_);
        ++iter;
      }
    }
  }

  if (!hosts_added.empty() || !to_be_removed.empty()) {
    priority_set_.updateHosts(0,
                              Upstream::HostSetImpl::partitionHosts(
                                  keeping_hosts, Upstream::HostsPerLocalityImpl::empty()),
                              {}, hosts_added, to_be_removed, std::nullopt, std::nullopt);
  }

  cleanup_timer_->enableTimer(cleanup_interval_);
}

BootstrapReverseConnection::UpstreamSocketManager* RevConCluster::getUpstreamSocketManager() const {
  auto* upstream_interface =
      Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
  ASSERT(upstream_interface != nullptr,
         "Upstream reverse socket interface should be validated during cluster creation");

  auto* upstream_socket_interface =
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(upstream_interface);
  ASSERT(upstream_socket_interface != nullptr,
         "Socket interface type should be validated during cluster creation");

  // TLS is initialized in onWorkerThreadInitialized() which is called before
  // request handling, so it should always be available when this method is called.
  auto* tls_registry = upstream_socket_interface->getLocalRegistry();
  ASSERT(tls_registry != nullptr,
         "TLS should be initialized by onWorkerThreadInitialized() before request handling");

  return tls_registry->socketManager();
}

BootstrapReverseConnection::ReverseTunnelAcceptorExtension*
RevConCluster::getAcceptorExtension() const {
  auto* upstream_interface =
      Network::socketInterface("envoy.bootstrap.reverse_tunnel.upstream_socket_interface");
  auto* acceptor =
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(upstream_interface);
  if (acceptor == nullptr) {
    return nullptr;
  }
  // getExtension() returns the process-wide extension and does not require thread-local state, so
  // this is safe to call from the main/admin thread.
  return acceptor->getExtension();
}

std::vector<Upstream::AdminEndpointProvider::AdminEndpoint> RevConCluster::adminEndpoints() const {
  std::vector<Upstream::AdminEndpointProvider::AdminEndpoint> endpoints;
  auto* extension = getAcceptorExtension();
  if (extension == nullptr) {
    return endpoints;
  }

  absl::ReaderMutexLock rlock(host_map_lock_);
  for (const auto& tunnel : extension->reachableTunnels()) {
    // tunnel.node_id is the host_map_ key; skip nodes that already have a real host so they are not
    // listed twice.
    if (host_map_.contains(tunnel.node_id)) {
      continue;
    }

    Upstream::AdminEndpointProvider::AdminEndpoint endpoint;
    // Placeholder 127.0.0.1:0 address; "[tenant:]cluster:node" hostname, matching the real host.
    endpoint.address = std::make_shared<UpstreamReverseConnectionAddress>(tunnel.node_id);
    endpoint.hostname =
        BootstrapReverseConnection::ReverseConnectionUtility::buildClusterScopedIdentifier(
            tunnel.node_id, tunnel.cluster_id);
    endpoint.weight = 1;
    endpoint.health = envoy::config::core::v3::HEALTHY;
    endpoint.gauges.emplace_back("rt_connection_count", tunnel.connection_count);
    endpoints.push_back(std::move(endpoint));
  }
  return endpoints;
}

RevConCluster::RevConCluster(
    const envoy::config::cluster::v3::Cluster& config, Upstream::ClusterFactoryContext& context,
    absl::Status& creation_status,
    const envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig&
        rev_con_config)
    : ClusterImplBase(config, context, creation_status),
      dispatcher_(context.serverFactoryContext().mainThreadDispatcher()),
      cluster_manager_(context.serverFactoryContext().clusterManager()),
      onboarding_(rev_con_config.onboarding()),
      cleanup_interval_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(rev_con_config, cleanup_interval, 60000))),
      cleanup_timer_(dispatcher_.createTimer([this]() -> void { cleanup(); })) {
  if (!creation_status.ok()) {
    return;
  }
  upstream_rq_all_tunnels_draining_ = &info()->statsScope().counterFromStatName(
      Stats::StatNameManagedStorage("upstream_rq_all_tunnels_draining",
                                    info()->statsScope().symbolTable())
          .statName());

  // Create the host-id formatter from the format string.
  auto formatter_or_error = Envoy::Formatter::FormatterImpl::create(
      rev_con_config.host_id_format(), /*omit_empty_values=*/false,
      Envoy::Formatter::BuiltInCommandParserFactoryHelper::commandParsers());
  host_id_formatter_ = std::move(*formatter_or_error);

  // Create the tenant-id formatter if configured.
  if (!rev_con_config.tenant_id_format().empty()) {
    auto tenant_formatter_or_error = Envoy::Formatter::FormatterImpl::create(
        rev_con_config.tenant_id_format(), /*omit_empty_values=*/false,
        Envoy::Formatter::BuiltInCommandParserFactoryHelper::commandParsers());
    tenant_id_formatter_ = std::move(*tenant_formatter_or_error);
  }

  // Schedule periodic cleanup.
  cleanup_timer_->enableTimer(cleanup_interval_);
}

absl::StatusOr<std::pair<Upstream::ClusterImplBaseSharedPtr, Upstream::ThreadAwareLoadBalancerPtr>>
RevConClusterFactory::createClusterWithConfig(
    const envoy::config::cluster::v3::Cluster& cluster,
    const envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig&
        proto_config,
    Upstream::ClusterFactoryContext& context) {
  if (cluster.lb_policy() != envoy::config::cluster::v3::Cluster::CLUSTER_PROVIDED) {
    return absl::InvalidArgumentError(
        fmt::format("cluster: LB policy {} is not valid for Cluster type {}. Only "
                    "'CLUSTER_PROVIDED' is allowed with cluster type 'REVERSE_CONNECTION'",
                    envoy::config::cluster::v3::Cluster::LbPolicy_Name(cluster.lb_policy()),
                    cluster.cluster_type().name()));
  }

  if (cluster.has_load_assignment()) {
    return absl::InvalidArgumentError(
        "Reverse Conn clusters must have no load assignment configured");
  }

  // Validate that the required bootstrap extension is configured using Envoy's standard utility.
  const std::string extension_name = "envoy.bootstrap.reverse_tunnel.upstream_socket_interface";
  auto* factory =
      Config::Utility::getAndCheckFactoryByName<Server::Configuration::BootstrapExtensionFactory>(
          extension_name, /*is_optional=*/true);
  if (factory == nullptr) {
    return absl::InvalidArgumentError(fmt::format(
        "Reverse connection cluster requires the upstream reverse tunnel bootstrap extension '{}' "
        "to be configured. Please add it to bootstrap_extensions in your bootstrap configuration.",
        extension_name));
  }

  // Validate that the factory is a ReverseTunnelAcceptor.
  auto* upstream_socket_interface =
      dynamic_cast<const BootstrapReverseConnection::ReverseTunnelAcceptor*>(factory);
  if (upstream_socket_interface == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("Bootstrap extension '{}' exists but is not of the expected type "
                    "(ReverseTunnelAcceptor). This indicates a configuration error.",
                    extension_name));
  }

  // Validate that if tenant isolation is enabled in bootstrap config, tenant_id_format is
  // configured.
  auto* extension = upstream_socket_interface->getExtension();
  if (extension != nullptr && extension->enableTenantIsolation() &&
      proto_config.tenant_id_format().empty()) {
    return absl::InvalidArgumentError(
        fmt::format("tenant_id_format must be configured for reverse connection cluster '{}' when "
                    "tenant isolation is enabled in the bootstrap configuration. Please configure "
                    "tenant_id_format in the reverse connection cluster configuration.",
                    cluster.name()));
  }

  // Validate the host_id_format early to catch formatter errors.
  auto validation_or_error = Envoy::Formatter::FormatterImpl::create(
      proto_config.host_id_format(), /*omit_empty_values=*/false,
      Envoy::Formatter::BuiltInCommandParserFactoryHelper::commandParsers());
  RETURN_IF_NOT_OK_REF(validation_or_error.status());

  // Validate the tenant_id_format if provided.
  if (!proto_config.tenant_id_format().empty()) {
    auto tenant_validation_or_error = Envoy::Formatter::FormatterImpl::create(
        proto_config.tenant_id_format(), /*omit_empty_values=*/false,
        Envoy::Formatter::BuiltInCommandParserFactoryHelper::commandParsers());
    RETURN_IF_NOT_OK_REF(tenant_validation_or_error.status());
  }

  if (proto_config.onboarding()) {
    RETURN_IF_NOT_OK(validateOnboardingProto(
        cluster, context.serverFactoryContext().clusterManager().bindConfig()));
  }

  absl::Status creation_status = absl::OkStatus();
  auto new_cluster =
      std::make_shared<RevConCluster>(cluster, context, creation_status, proto_config);
  RETURN_IF_NOT_OK(creation_status);
  if (proto_config.onboarding()) {
    RETURN_IF_NOT_OK(validateOnboardingInfo(cluster, *new_cluster->info()));
  }
  auto lb = std::make_unique<RevConCluster::ThreadAwareLoadBalancer>(new_cluster);
  return std::make_pair(new_cluster, std::move(lb));
}

// Onboarding fills one pool per host, the default-priority HTTP/2 pool of a request with no socket
// or transport socket options, and the breakers bound it. Every option that splits that pool from
// a request's, drains, retires or evicts it, closes its connections or leaves it unbounded, must be
// refused here or in validateOnboardingInfo(). This half reads the proto alone, before the cluster
// is built.
absl::Status RevConClusterFactory::validateOnboardingProto(
    const envoy::config::cluster::v3::Cluster& cluster,
    const std::optional<envoy::config::core::v3::BindConfig>& bootstrap_bind_config) {
  // An unset max_connections resolves to a default, so the proto says whether it is set.
  const auto& breakers = cluster.circuit_breakers();
  const auto* thresholds = defaultPriorityThresholds(breakers.thresholds());
  if (thresholds == nullptr || !thresholds->has_max_connections() ||
      thresholds->max_connections().value() == 0) {
    return refuseOnboarding(cluster, "needs a default-priority max_connections above 0");
  }
  const auto* per_host_thresholds = defaultPriorityThresholds(breakers.per_host_thresholds());
  if (per_host_thresholds == nullptr || !per_host_thresholds->has_max_connections() ||
      per_host_thresholds->max_connections().value() == 0) {
    return refuseOnboarding(cluster,
                            "needs a default-priority per_host_thresholds max_connections above 0");
  }
  for (const auto& threshold : breakers.thresholds()) {
    if (threshold.has_max_connection_pools()) {
      return refuseOnboarding(cluster, "must not set max_connection_pools");
    }
  }
  const auto& preconnect = cluster.preconnect_policy();
  if (hasRatioOtherThanOne(preconnect.has_per_upstream_preconnect_ratio(),
                           preconnect.per_upstream_preconnect_ratio()) ||
      hasRatioOtherThanOne(preconnect.has_predictive_preconnect_ratio(),
                           preconnect.predictive_preconnect_ratio())) {
    return refuseOnboarding(cluster, "must leave the preconnect ratios at 1");
  }
  if (cluster.health_checks_size() > 0) {
    return refuseOnboarding(cluster, "must not set health checks");
  }
  if (cluster.has_outlier_detection()) {
    return refuseOnboarding(cluster, "must not set outlier detection");
  }
  // A matcher resolves the transport socket per request, and a transport socket that hashes a
  // request's options into the pool key splits the pool, so only these two are accepted.
  if (cluster.transport_socket_matches_size() > 0 || cluster.has_transport_socket_matcher()) {
    return refuseOnboarding(cluster,
                            "must not set transport_socket_matches or transport_socket_matcher");
  }
  // The transport socket's and the upstream config's types are read as Envoy reads them to pick
  // their factories, through a TypedStruct.
  if (cluster.has_transport_socket()) {
    const absl::StatusOr<std::string> type =
        Config::Utility::getFactoryTypeOrStatus(cluster.transport_socket().typed_config());
    RETURN_IF_NOT_OK_REF(type.status());
    if (*type != "envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer" &&
        *type != "envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext") {
      return refuseOnboarding(
          cluster, absl::StrCat("must use a raw_buffer or tls transport socket, not ", *type));
    }
  }
  // Only these two factories hand a request whose route has no connect_config to the cluster's
  // HTTP pool, so any other is refused.
  if (cluster.has_upstream_config()) {
    const absl::StatusOr<std::string> type =
        Config::Utility::getFactoryTypeOrStatus(cluster.upstream_config().typed_config());
    RETURN_IF_NOT_OK_REF(type.status());
    if (*type != "envoy.extensions.upstreams.http.generic.v3.GenericConnectionPoolProto" &&
        *type != "envoy.extensions.upstreams.http.http.v3.HttpConnectionPoolProto") {
      return refuseOnboarding(
          cluster, absl::StrCat("must use the generic or http upstream_config, not ", *type));
    }
  }
  // Any protocol options extension can replace the connection's codec, so only the HTTP protocol
  // options and the reverse tunnel codec are accepted until another is reviewed. Envoy picks a
  // protocol options factory by its key, whatever type the value names, and reads the HTTP
  // protocol options only under their own name.
  for (const auto& [name, options] : cluster.typed_extension_protocol_options()) {
    if (name != "envoy.extensions.upstreams.http.v3.HttpProtocolOptions" &&
        name !=
            "envoy.extensions.upstreams.http.reverse_tunnel.v3.ReverseTunnelUpstreamCodecOptions") {
      return refuseOnboarding(
          cluster,
          absl::StrCat("must set only the http and reverse tunnel codec protocol options, not ",
                       name));
    }
  }
  if (cluster.connection_pool_per_downstream_connection()) {
    return refuseOnboarding(cluster, "must not set connection_pool_per_downstream_connection");
  }
  // A connection binds its source address before its connect, and binding a connected tunnel
  // fails, so the connection would close at once. A local address selector can return a source
  // address too. The cluster's bind config overrides the bootstrap's. A bind config with extra or
  // additional source addresses and no source address fails to load anyway, in
  // createUpstreamLocalAddressSelector(), so the source address covers them.
  const envoy::config::core::v3::BindConfig* bind_config =
      cluster.has_upstream_bind_config()
          ? &cluster.upstream_bind_config()
          : (bootstrap_bind_config.has_value() ? &*bootstrap_bind_config : nullptr);
  if (bind_config != nullptr &&
      (bind_config->has_source_address() || bind_config->has_local_address_selector())) {
    return refuseOnboarding(cluster,
                            "must not bind a source address or set a local_address_selector");
  }
  if (cluster.common_lb_config().close_connections_on_host_set_change()) {
    return refuseOnboarding(cluster, "must not set close_connections_on_host_set_change");
  }
  return absl::OkStatus();
}

// The half that reads the resolved info, which merges the typed HTTP protocol options with the
// deprecated cluster-level aliases.
absl::Status
RevConClusterFactory::validateOnboardingInfo(const envoy::config::cluster::v3::Cluster& cluster,
                                             const Upstream::ClusterInfo& info) {
  using Features = Upstream::ClusterInfo::Features;
  // auto_config sets HTTP2 too, and can negotiate HTTP/1.1 or HTTP/3 instead.
  if ((info.features() & Features::USE_ALPN) != 0) {
    return refuseOnboarding(cluster, "must not use auto_config");
  }
  // HTTP/2 alone. Any other feature bit, one added later included, is refused until it is
  // reviewed for onboarding. Closing connections on a health failure needs health checks or
  // outlier detection, which are refused.
  if ((info.features() & ~Features::CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE) != Features::HTTP2) {
    return refuseOnboarding(cluster, "must use explicit HTTP/2");
  }
  const auto& keepalive = info.httpProtocolOptions().http2Options().connection_keepalive();
  if (!keepalive.has_interval() || keepalive.interval().seconds() < 1) {
    return refuseOnboarding(cluster,
                            "needs an HTTP/2 connection_keepalive interval of at least 1s");
  }
  // An unset idle_timeout resolves to an hour, and only an explicit 0 resolves to none.
  if (info.idleTimeout().has_value()) {
    return refuseOnboarding(cluster, "needs an idle_timeout of 0");
  }
  if (info.maxRequestsPerConnection() != 0) {
    return refuseOnboarding(cluster, "must not set max_requests_per_connection");
  }
  if (info.maxConnectionDuration().has_value()) {
    return refuseOnboarding(cluster, "must not set max_connection_duration");
  }
  const auto& upstream_options = info.httpProtocolOptions().upstreamHttpProtocolOptions();
  if (upstream_options.has_value() &&
      (upstream_options->auto_sni() || !upstream_options->override_auto_sni_header().empty() ||
       upstream_options->auto_san_validation())) {
    return refuseOnboarding(
        cluster, "must not set auto_sni, override_auto_sni_header or auto_san_validation");
  }
  return absl::OkStatus();
}

/**
 * Static registration for the rev-con cluster factory. @see RegisterFactory.
 */
REGISTER_FACTORY(RevConClusterFactory, Upstream::ClusterFactory);

} // namespace ReverseConnection
} // namespace Extensions
} // namespace Envoy
