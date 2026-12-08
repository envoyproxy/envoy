#include "source/common/upstream/cluster_manager_impl.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/common/conn_pool.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/grpc/async_client.h"
#include "envoy/network/dns.h"
#include "envoy/runtime/runtime.h"
#include "envoy/stats/scope.h"
#include "envoy/tcp/async_tcp_client.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "source/common/access_log/access_log_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/fmt.h"
#include "source/common/common/hash.h"
#include "source/common/common/utility.h"
#include "source/common/config/dependent_type_urls.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/config/utility.h"
#include "source/common/config/xds_resource.h"
#include "source/common/grpc/async_client_manager_impl.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/http/http1/conn_pool.h"
#include "source/common/http/http2/conn_pool.h"
#include "source/common/http/mixed_conn_pool.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/router.h"
#include "source/common/router/shadow_writer_impl.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/prefix_utility.h"
#include "source/common/stats/utility.h"
#include "source/common/tcp/conn_pool.h"
#include "source/common/upstream/cds_api_impl.h"
#include "source/common/upstream/cluster_factory_impl.h"
#include "source/common/upstream/load_balancer_context_base.h"
#include "source/common/upstream/load_stats_reporter_impl.h"
#include "source/common/upstream/priority_conn_pool_map_impl.h"
#include "source/server/generic_factory_context.h"

#include "absl/hash/hash.h"
#include "absl/status/status.h"

#ifdef ENVOY_ENABLE_QUIC
#include "source/common/http/conn_pool_grid.h"
#include "source/common/http/http3/conn_pool.h"
#include "source/common/quic/client_connection_factory_impl.h"
#endif

namespace Envoy {
namespace Upstream {
namespace {

// The factory a cluster's main-thread priority set creates host sets with, so its worker copies
// create the same type. Null for clusters whose priority set is not a PrioritySetImpl.
HostSetFactory hostSetFactoryOf(const Cluster& cluster) {
  const auto* priority_set = dynamic_cast<const PrioritySetImpl*>(&cluster.prioritySet());
  return priority_set != nullptr ? priority_set->hostSetFactory() : nullptr;
}

void addOptionsIfNotNull(Network::Socket::OptionsSharedPtr& options,
                         const Network::Socket::OptionsSharedPtr& to_add) {
  if (to_add != nullptr) {
    Network::Socket::appendOptions(options, to_add);
  }
}

// Helper function to make sure each protocol in expected_protocols is present
// in protocols (only used for an ASSERT in debug builds)
bool contains(const std::vector<Http::Protocol>& protocols,
              const std::vector<Http::Protocol>& expected_protocols) {
  for (auto protocol : expected_protocols) {
    if (std::find(protocols.begin(), protocols.end(), protocol) == protocols.end()) {
      return false;
    }
  }
  return true;
}

std::optional<Http::HttpServerPropertiesCache::Origin>
getOrigin(const Network::TransportSocketOptionsConstSharedPtr& options, HostConstSharedPtr host) {
  std::string sni = std::string(host->transportSocketFactory().defaultServerNameIndication());
  if (options && options->serverNameOverride().has_value()) {
    sni = options->serverNameOverride().value();
  }
  if (sni.empty() || !host->address() || !host->address()->ip()) {
    return std::nullopt;
  }
  return {{"https", sni, host->address()->ip()->port()}};
}

bool isBlockingAdsCluster(const envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                          absl::string_view cluster_name) {
  bool blocking_ads_cluster = false;
  if (bootstrap.dynamic_resources().has_ads_config()) {
    const auto& ads_config_source = bootstrap.dynamic_resources().ads_config();
    // We only care about EnvoyGrpc, not GoogleGrpc, because we only need to delay ADS mux
    // initialization if it uses an Envoy cluster that needs to be initialized first. We don't
    // depend on the same cluster initialization when opening a gRPC stream for GoogleGrpc.
    blocking_ads_cluster =
        (ads_config_source.grpc_services_size() > 0 &&
         ads_config_source.grpc_services(0).has_envoy_grpc() &&
         ads_config_source.grpc_services(0).envoy_grpc().cluster_name() == cluster_name);
    if (Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_failover_support")) {
      // Validate the failover server if there is one.
      blocking_ads_cluster |=
          (ads_config_source.grpc_services_size() == 2 &&
           ads_config_source.grpc_services(1).has_envoy_grpc() &&
           ads_config_source.grpc_services(1).envoy_grpc().cluster_name() == cluster_name);
    }
  }
  return blocking_ads_cluster;
}

} // namespace

void ClusterManagerInitHelper::addCluster(ClusterManagerCluster& cm_cluster) {
  // See comments in ClusterManagerImpl::addOrUpdateCluster() for why this is only called during
  // server initialization.
  ASSERT(state_ != State::AllClustersInitialized);

  const auto initialize_cb = [&cm_cluster, this] {
    RETURN_IF_NOT_OK(onClusterInit(cm_cluster));
    cm_cluster.cluster().info()->configUpdateStats().warming_state_.set(0);
    return absl::OkStatus();
  };
  Cluster& cluster = cm_cluster.cluster();

  cluster.info()->configUpdateStats().warming_state_.set(1);
  if (cluster.initializePhase() == Cluster::InitializePhase::Primary) {
    // Remove the previous cluster before the cluster object is destroyed.
    primary_init_clusters_.insert_or_assign(cm_cluster.cluster().info()->name(), &cm_cluster);
    cluster.initialize(initialize_cb);
  } else {
    ASSERT(cluster.initializePhase() == Cluster::InitializePhase::Secondary);
    // Remove the previous cluster before the cluster object is destroyed.
    secondary_init_clusters_.insert_or_assign(cm_cluster.cluster().info()->name(), &cm_cluster);
    if (started_secondary_initialize_) {
      // This can happen if we get a second CDS update that adds new clusters after we have
      // already started secondary init. In this case, just immediately initialize.
      cluster.initialize(initialize_cb);
    }
  }

  ENVOY_LOG(debug, "cm init: adding: cluster={} primary={} secondary={}", cluster.info()->name(),
            primary_init_clusters_.size(), secondary_init_clusters_.size());
}

absl::Status ClusterManagerInitHelper::onClusterInit(ClusterManagerCluster& cluster) {
  ASSERT(state_ != State::AllClustersInitialized);
  RETURN_IF_NOT_OK(per_cluster_init_callback_(cluster));
  removeCluster(cluster);
  return absl::OkStatus();
}

void ClusterManagerInitHelper::removeCluster(ClusterManagerCluster& cluster) {
  if (state_ == State::AllClustersInitialized) {
    return;
  }

  // There is a remote edge case where we can remove a cluster via CDS that has not yet been
  // initialized. When called via the remove cluster API this code catches that case.
  absl::flat_hash_map<std::string, ClusterManagerCluster*>* cluster_map;
  if (cluster.cluster().initializePhase() == Cluster::InitializePhase::Primary) {
    cluster_map = &primary_init_clusters_;
  } else {
    ASSERT(cluster.cluster().initializePhase() == Cluster::InitializePhase::Secondary);
    cluster_map = &secondary_init_clusters_;
  }

  // It is possible that the cluster we are removing has already been initialized, and is not
  // present in the initializer map. If so, this is fine as a CDS update may happen for a
  // cluster with the same name. See the case "UpdateAlreadyInitialized" of the
  // target //test/common/upstream:cluster_manager_impl_test.
  auto iter = cluster_map->find(cluster.cluster().info()->name());
  if (iter != cluster_map->end() && iter->second == &cluster) {
    cluster_map->erase(iter);
  }
  ENVOY_LOG(debug, "cm init: init complete: cluster={} primary={} secondary={}",
            cluster.cluster().info()->name(), primary_init_clusters_.size(),
            secondary_init_clusters_.size());
  maybeFinishInitialize();
}

void ClusterManagerInitHelper::initializeSecondaryClusters() {
  started_secondary_initialize_ = true;
  // Cluster::initialize() method can modify the map of secondary_init_clusters_ to remove
  // the item currently being initialized, so we eschew range-based-for and do this complicated
  // dance to increment the iterator before calling initialize.
  for (auto iter = secondary_init_clusters_.begin(); iter != secondary_init_clusters_.end();) {
    ClusterManagerCluster* cluster = iter->second;
    ENVOY_LOG(debug, "initializing secondary cluster {}", iter->first);
    ++iter;
    cluster->cluster().initialize([cluster, this] { return onClusterInit(*cluster); });
  }
}

void ClusterManagerInitHelper::maybeFinishInitialize() {
  // Do not do anything if we are still doing the initial static load or if we are waiting for
  // CDS initialize.
  ENVOY_LOG(debug, "maybe finish initialize state: {}", enumToInt(state_));
  if (state_ == State::Loading || state_ == State::WaitingToStartCdsInitialization) {
    return;
  }

  ASSERT(state_ == State::WaitingToStartSecondaryInitialization ||
         state_ == State::CdsInitialized ||
         state_ == State::WaitingForPrimaryInitializationToComplete);
  ENVOY_LOG(debug, "maybe finish initialize primary init clusters empty: {}",
            primary_init_clusters_.empty());
  // If we are still waiting for primary clusters to initialize, do nothing.
  if (!primary_init_clusters_.empty()) {
    return;
  } else if (state_ == State::WaitingForPrimaryInitializationToComplete) {
    state_ = State::WaitingToStartSecondaryInitialization;
    if (primary_clusters_initialized_callback_) {
      primary_clusters_initialized_callback_();
    }
    return;
  }

  // If we are still waiting for secondary clusters to initialize, see if we need to first call
  // initialize on them. This is only done once.
  ENVOY_LOG(debug, "maybe finish initialize secondary init clusters empty: {}",
            secondary_init_clusters_.empty());
  if (!secondary_init_clusters_.empty()) {
    if (!started_secondary_initialize_) {
      ENVOY_LOG(info, "cm init: initializing secondary clusters");
      // Secondary cluster initialization may create EDS, LEDS, and SDS subscriptions.
      const auto cluster_type_url = Config::getTypeUrl<envoy::config::cluster::v3::Cluster>();
      Config::ScopedResume resume = xds_manager_.pause(Config::dependentTypeUrls(cluster_type_url));
      initializeSecondaryClusters();
    }
    return;
  }

  // At this point, if we are doing static init, and we have CDS, start CDS init. Otherwise, move
  // directly to initialized.
  started_secondary_initialize_ = false;
  ENVOY_LOG(debug, "maybe finish initialize cds api ready: {}", cds_ != nullptr);
  if (state_ == State::WaitingToStartSecondaryInitialization && cds_) {
    ENVOY_LOG(info, "cm init: initializing cds");
    state_ = State::WaitingToStartCdsInitialization;
    cds_->initialize();
  } else {
    ENVOY_LOG(info, "cm init: all clusters initialized");
    state_ = State::AllClustersInitialized;
    if (initialized_callback_) {
      initialized_callback_();
    }
  }
}

void ClusterManagerInitHelper::onStaticLoadComplete() {
  ASSERT(state_ == State::Loading);
  // After initialization of primary clusters has completed, transition to
  // waiting for signal to initialize secondary clusters and then CDS.
  state_ = State::WaitingForPrimaryInitializationToComplete;
  maybeFinishInitialize();
}

void ClusterManagerInitHelper::startInitializingSecondaryClusters() {
  ASSERT(state_ == State::WaitingToStartSecondaryInitialization);
  ENVOY_LOG(debug, "continue initializing secondary clusters");
  maybeFinishInitialize();
}

void ClusterManagerInitHelper::setCds(CdsApi* cds) {
  ASSERT(state_ == State::Loading);
  cds_ = cds;
  if (cds_) {
    cds_->setInitializedCb([this]() -> void {
      ASSERT(state_ == State::WaitingToStartCdsInitialization);
      state_ = State::CdsInitialized;
      maybeFinishInitialize();
    });
  }
}

void ClusterManagerInitHelper::setInitializedCb(
    ClusterManager::InitializationCompleteCallback callback) {
  if (state_ == State::AllClustersInitialized) {
    callback();
  } else {
    initialized_callback_ = callback;
  }
}

void ClusterManagerInitHelper::setPrimaryClustersInitializedCb(
    ClusterManager::PrimaryClustersReadyCallback callback) {
  // The callback must be set before or at the `WaitingToStartSecondaryInitialization` state.
  ASSERT(state_ == State::WaitingToStartSecondaryInitialization ||
         state_ == State::WaitingForPrimaryInitializationToComplete || state_ == State::Loading);
  if (state_ == State::WaitingToStartSecondaryInitialization) {
    // This is the case where all clusters are STATIC and without health checking.
    callback();
  } else {
    primary_clusters_initialized_callback_ = callback;
  }
}

ClusterManagerImpl::ClusterManagerImpl(const envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                                       ClusterManagerFactory& factory,
                                       Server::Configuration::ServerFactoryContext& context,
                                       absl::Status& creation_status)
    : context_(context), factory_(factory), runtime_(context.runtime()),
      stats_(context.serverScope().store()), tls_(context.threadLocal()),
      xds_manager_(context.xdsManager()), random_(context.api().randomGenerator()),
      deferred_cluster_creation_(bootstrap.cluster_manager().enable_deferred_cluster_creation()),
      bind_config_(bootstrap.cluster_manager().has_upstream_bind_config()
                       ? std::make_optional(bootstrap.cluster_manager().upstream_bind_config())
                       : std::nullopt),
      local_info_(context.localInfo()), cm_stats_(generateStats(*stats_.rootScope())),
      odcds_discovery_stats_(generateOdCdsDiscoveryStats(*stats_.rootScope())),
      init_helper_(xds_manager_,
                   [this](ClusterManagerCluster& cluster) { return onClusterInit(cluster); }),
      time_source_(context.timeSource()), dispatcher_(context.mainThreadDispatcher()),
      http_context_(context.httpContext()), router_context_(context.routerContext()),
      cluster_stat_names_(stats_.symbolTable()),
      cluster_config_update_stat_names_(stats_.symbolTable()),
      cluster_lb_stat_names_(stats_.symbolTable()),
      cluster_endpoint_stat_names_(stats_.symbolTable()),
      cluster_load_report_stat_names_(stats_.symbolTable()),
      cluster_circuit_breakers_stat_names_(stats_.symbolTable()),
      cluster_request_response_size_stat_names_(stats_.symbolTable()),
      cluster_timeout_budget_stat_names_(stats_.symbolTable()),
      common_lb_config_pool_(
          std::make_shared<SharedPool::ObjectSharedPool<
              const envoy::config::cluster::v3::Cluster::CommonLbConfig, MessageUtil, MessageUtil>>(
              dispatcher_)),
      shutdown_(false) {
  // The router filter config used by async clients depends on server-wide state only, so build a
  // single instance here and share it with the async client of every cluster on every worker
  // thread. This must happen on the main thread, before any worker can call httpAsyncClient().
  async_client_router_config_ = std::make_shared<Router::FilterConfig>(
      context_, *stats_.rootScope(), http_context_.asyncClientStatPrefix(), *stats_.rootScope(),
      *this, runtime_, random_, std::make_unique<Router::ShadowWriterImpl>(*this), true, false,
      false, false, false, false, false, Protobuf::RepeatedPtrField<std::string>{}, time_source_,
      http_context_, router_context_);

  if (auto admin = context.admin(); admin.has_value()) {
    config_tracker_entry_ = admin->getConfigTracker().add(
        "clusters", [this](const Matchers::StringMatcher& name_matcher) {
          return dumpClusterConfigs(name_matcher);
        });
  }
  async_client_manager_ = std::make_unique<Grpc::AsyncClientManagerImpl>(
      bootstrap.grpc_async_client_manager_config(), context, context.grpcContext().statNames());
  const auto& cm_config = bootstrap.cluster_manager();
  if (cm_config.has_outlier_detection()) {
    const std::string event_log_file_path = cm_config.outlier_detection().event_log_path();
    if (!event_log_file_path.empty()) {
      auto outlier_or_error = Outlier::EventLoggerImpl::create(context.accessLogManager(),
                                                               event_log_file_path, time_source_);
      SET_AND_RETURN_IF_NOT_OK(outlier_or_error.status(), creation_status);
      outlier_event_logger_ = std::move(*outlier_or_error);
    }
  }

  // We need to know whether we're zone aware early on, so make sure we do this lookup
  // before we load any clusters.
  if (!cm_config.local_cluster_name().empty()) {
    local_cluster_name_ = cm_config.local_cluster_name();
  }

  // Now that the async-client manager is set, the xDS-Manager can be initialized.
  SET_AND_RETURN_IF_NOT_OK(xds_manager_.initialize(bootstrap, this), creation_status);
}

absl::Status
ClusterManagerImpl::initialize(const envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
  ASSERT(!initialized_);
  initialized_ = true;

  // Cluster loading happens in two phases: first all the primary clusters are loaded, and then all
  // the secondary clusters are loaded. As it currently stands all non-EDS clusters and EDS which
  // load endpoint definition from file are primary and
  // (REST,GRPC,DELTA_GRPC) EDS clusters are secondary. This two phase
  // loading is done because in v2 configuration each EDS cluster individually sets up a
  // subscription. When this subscription is an API source the cluster will depend on a non-EDS
  // cluster, so the non-EDS clusters must be loaded first.
  auto is_primary_cluster = [](const envoy::config::cluster::v3::Cluster& cluster) -> bool {
    return cluster.type() != envoy::config::cluster::v3::Cluster::EDS ||
           (cluster.type() == envoy::config::cluster::v3::Cluster::EDS &&
            Config::SubscriptionFactory::isPathBasedConfigSource(
                cluster.eds_cluster_config().eds_config().config_source_specifier_case()));
  };
  // Build book-keeping for which clusters are primary. This is useful when we
  // invoke loadCluster() below and it needs the complete set of primaries.
  for (const auto& cluster : bootstrap.static_resources().clusters()) {
    if (is_primary_cluster(cluster)) {
      primary_clusters_.insert(cluster.name());
    }
  }

  bool has_ads_cluster = false;
  // Load all the primary clusters.
  for (const auto& cluster : bootstrap.static_resources().clusters()) {
    if (is_primary_cluster(cluster)) {
      const bool required_for_ads = isBlockingAdsCluster(bootstrap, cluster.name());
      has_ads_cluster |= required_for_ads;
      // TODO(abeyad): Consider passing a lambda for a "post-cluster-init" callback, which would
      // include a conditional ads_mux_->start() call, if other uses cases for "post-cluster-init"
      // functionality pops up.
      auto status_or_cluster =
          loadCluster(cluster, MessageUtil::hash(cluster),
                      HashUtil::xxHash64(MessageUtil::serializeDeterministically(cluster)), "",
                      /*added_via_api=*/false, required_for_ads, active_clusters_);
      RETURN_IF_NOT_OK_REF(status_or_cluster.status());
    }
  }

  // Now setup ADS if needed, this might rely on a primary cluster.
  RETURN_IF_NOT_OK(xds_manager_.initializeAdsConnections(bootstrap));

  // After ADS is initialized, load EDS static clusters as EDS config may potentially need ADS.
  for (const auto& cluster : bootstrap.static_resources().clusters()) {
    // Now load all the secondary clusters.
    if (cluster.type() == envoy::config::cluster::v3::Cluster::EDS &&
        !Config::SubscriptionFactory::isPathBasedConfigSource(
            cluster.eds_cluster_config().eds_config().config_source_specifier_case())) {
      ASSERT(!isBlockingAdsCluster(bootstrap, cluster.name()));
      // Passing "false" for required_for_ads because an ADS cluster cannot be
      // defined using EDS (or non-primary cluster).
      auto status_or_cluster =
          loadCluster(cluster, MessageUtil::hash(cluster),
                      HashUtil::xxHash64(MessageUtil::serializeDeterministically(cluster)), "",
                      /*added_via_api=*/false, /*required_for_ads=*/false, active_clusters_);
      if (!status_or_cluster.status().ok()) {
        return status_or_cluster.status();
      }
    }
  }

  cm_stats_.cluster_added_.add(bootstrap.static_resources().clusters().size());
  updateClusterCounts();

  std::optional<ThreadLocalClusterManagerImpl::LocalClusterParams> local_cluster_params;
  if (local_cluster_name_) {
    auto local_cluster = active_clusters_.find(local_cluster_name_.value());
    if (local_cluster == active_clusters_.end()) {
      return absl::InvalidArgumentError(
          fmt::format("local cluster '{}' must be defined", local_cluster_name_.value()));
    }
    local_cluster_params.emplace();
    local_cluster_params->info_ = local_cluster->second->cluster().info();
    local_cluster_params->load_balancer_factory_ = local_cluster->second->loadBalancerFactory();
    local_cluster_params->host_set_factory_ = hostSetFactoryOf(local_cluster->second->cluster());
    local_cluster->second->setAddedOrUpdated();
  }

  // Once the initial set of static bootstrap clusters are created (including the local cluster),
  // we can instantiate the thread local cluster manager.
  tls_.set([this, local_cluster_params](Event::Dispatcher& dispatcher) {
    return std::make_shared<ThreadLocalClusterManagerImpl>(*this, dispatcher, local_cluster_params);
  });

  struct AsyncClientAccessLog : public AccessLog::Instance {
    AsyncClientAccessLog(AccessLog::InstanceSharedPtr log, ThreadLocal::Instance& tls)
        : log_(std::move(log)), tls_(tls) {}
    void log(const AccessLog::LogContext& context, const StreamInfo::StreamInfo& info) override {
      // Async streams can outlive the TLS slots used by formatters and extension filters.
      if (!tls_.isShutdown()) {
        log_->log(context, info);
      }
    }
    const AccessLog::InstanceSharedPtr log_;
    ThreadLocal::Instance& tls_;
  };

  // Formatters and extension filters may depend on static clusters and thread local state.
  // gRPC/OTLP sinks are excluded because they would log their own async client exports.
  Server::GenericFactoryContextImpl generic_context(context_, context_.messageValidationVisitor());
  for (const auto& log : bootstrap.cluster_manager().async_client_upstream_log()) {
    const std::string type = Config::Utility::getFactoryType(log.typed_config());
    if (type != "envoy.extensions.access_loggers.file.v3.FileAccessLog" &&
        type != "envoy.extensions.access_loggers.stream.v3.StdoutAccessLog" &&
        type != "envoy.extensions.access_loggers.stream.v3.StderrAccessLog") {
      return absl::InvalidArgumentError(
          fmt::format("async_client_upstream_log: unsupported access logger type '{}'; only file "
                      "and stdout/stderr access loggers are supported",
                      type));
    }
    async_client_router_config_->upstream_logs_.push_back(std::make_shared<AsyncClientAccessLog>(
        AccessLog::AccessLogFactory::fromProto(log, generic_context), context_.threadLocal()));
  }

  const auto& dyn_resources = bootstrap.dynamic_resources();
  // We can now potentially create the CDS API once the backing cluster exists.
  if (dyn_resources.has_cds_config() || !dyn_resources.cds_resources_locator().empty()) {
    std::unique_ptr<xds::core::v3::ResourceLocator> cds_resources_locator;
    if (!dyn_resources.cds_resources_locator().empty()) {
      auto url_or_error =
          Config::XdsResourceIdentifier::decodeUrl(dyn_resources.cds_resources_locator());
      RETURN_IF_NOT_OK_REF(url_or_error.status());
      cds_resources_locator =
          std::make_unique<xds::core::v3::ResourceLocator>(std::move(url_or_error.value()));
    }
    // In case cds_config is configured and the new xDS-TP configs are used,
    // then the CdsApi will need to track the resources, as the xDS-TP configs
    // may be used for OD-CDS. If this is not set, the SotW update may override
    // the OD-CDS resources.
    const bool support_multi_ads_sources =
        bootstrap.has_default_config_source() || !bootstrap.config_sources().empty();
    auto cds_or_error = factory_.createCds(dyn_resources.cds_config(), cds_resources_locator.get(),
                                           *this, support_multi_ads_sources);
    RETURN_IF_NOT_OK_REF(cds_or_error.status())
    cds_api_ = std::move(*cds_or_error);
    init_helper_.setCds(cds_api_.get());
  } else {
    init_helper_.setCds(nullptr);
  }

  // Proceed to add all static bootstrap clusters to the init manager. This will immediately
  // initialize any primary clusters. Post-init processing further initializes any thread
  // aware load balancer and sets up the per-worker host set updates.
  for (auto& cluster : active_clusters_) {
    init_helper_.addCluster(*cluster.second);
  }

  // Potentially move to secondary initialization on the static bootstrap clusters if all primary
  // clusters have already initialized. (E.g., if all static).
  init_helper_.onStaticLoadComplete();

  // Initialize the ADS and xDS-TP config based connections.
  if (!has_ads_cluster) {
    // There is no ADS cluster, so we won't be starting the ADS mux after a cluster has finished
    // initializing, so we must start ADS here.
    xds_manager_.adsMux()->start();
  }
  // TODO(adisuissa): to ensure parity with the non-xdstp-config-based ADS
  // we need to change this to only be invoked for Envoy-based clusters when
  // they are ready (this is needed to avoid early connection attempts in the
  // DNS based clusters).
  xds_manager_.startXdstpAdsMuxes();
  return absl::OkStatus();
}

absl::Status ClusterManagerImpl::initializeSecondaryClusters(
    const envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
  init_helper_.startInitializingSecondaryClusters();

  const auto& cm_config = bootstrap.cluster_manager();
  if (cm_config.has_load_stats_config()) {
    const auto& load_stats_config = cm_config.load_stats_config();

    absl::Status status = Config::Utility::checkTransportVersion(load_stats_config);
    RETURN_IF_NOT_OK(status);
    absl::StatusOr<Grpc::RawAsyncClientSharedPtr> client_or_error;
    if (Runtime::runtimeFeatureEnabled("envoy.restart_features.use_cached_grpc_client_for_xds")) {
      absl::StatusOr<Envoy::OptRef<const envoy::config::core::v3::GrpcService>> maybe_grpc_service =
          Envoy::Config::Utility::getGrpcConfigFromApiConfigSource(load_stats_config,
                                                                   /*grpc_service_idx*/ 0,
                                                                   /*xdstp_config_source*/ false);
      RETURN_IF_NOT_OK_REF(maybe_grpc_service.status());
      if (maybe_grpc_service.value().has_value()) {
        client_or_error = async_client_manager_->getOrCreateRawAsyncClientWithHashKey(
            Grpc::GrpcServiceConfigWithHashKey(*maybe_grpc_service.value()), *stats_.rootScope(),
            /*skip_cluster_check*/ false);
      } else {
        return absl::InvalidArgumentError("Invalid grpc service.");
      }
    } else {
      auto factory_or_error = Config::Utility::factoryForGrpcApiConfigSource(
          *async_client_manager_, load_stats_config, *stats_.rootScope(), false, 0, false);
      RETURN_IF_NOT_OK_REF(factory_or_error.status());
      client_or_error = factory_or_error.value()->createUncachedRawAsyncClient();
    }
    RETURN_IF_NOT_OK_REF(client_or_error.status());
    load_stats_reporter_ = std::make_unique<LoadStatsReporterImpl>(
        local_info_, *this, *stats_.rootScope(), std::move(client_or_error.value()), dispatcher_);
  }
  return absl::OkStatus();
}

ClusterManagerStats ClusterManagerImpl::generateStats(Stats::Scope& scope) {
  const std::string final_prefix = "cluster_manager.";
  return {ALL_CLUSTER_MANAGER_STATS(POOL_COUNTER_PREFIX(scope, final_prefix),
                                    POOL_GAUGE_PREFIX(scope, final_prefix))};
}

OdCdsDiscoveryStats ClusterManagerImpl::generateOdCdsDiscoveryStats(Stats::Scope& scope) {
  return {ALL_ODCDS_DISCOVERY_STATS(POOL_COUNTER_PREFIX(scope, "cluster_manager.odcds."))};
}

ThreadLocalClusterManagerStats
ClusterManagerImpl::ThreadLocalClusterManagerImpl::generateStats(Stats::Scope& scope,
                                                                 const std::string& thread_name) {
  // thread_local_cluster_manager.(worker_<id>.)*: a worker thread contributes the
  // envoy.worker_id tag; any other thread name (the main thread) stays a plain segment.
  const auto prefix =
      Stats::workerStatPrefix(scope.symbolTable(), "thread_local_cluster_manager.", thread_name);
  Stats::LiteScopeHelper helper(scope, prefix.baseName(), prefix.tags(), prefix.name());
  return {ALL_THREAD_LOCAL_CLUSTER_MANAGER_STATS(POOL_GAUGE(helper))};
}

absl::Status ClusterManagerImpl::onClusterInit(ClusterManagerCluster& cm_cluster) {
  // This routine is called when a cluster has finished initializing. The cluster has not yet
  // been setup for cross-thread updates to avoid needless updates during initialization. The order
  // of operations here is important. We start by initializing the thread aware load balancer if
  // needed. This must happen first so cluster updates are heard first by the load balancer.
  // Also, it assures that all of clusters which this function is called should be always active.
  auto& cluster = cm_cluster.cluster();
  auto cluster_data = warming_clusters_.find(cluster.info()->name());
  // We have a situation that clusters will be immediately active, such as static and primary
  // cluster. So we must have this prevention logic here.
  if (cluster_data != warming_clusters_.end()) {
    clusterWarmingToActive(cluster.info()->name());
    cds_pauses_.erase(cluster.info()->name());
    updateClusterCounts();
  }
  cluster_data = active_clusters_.find(cluster.info()->name());

  if (cluster_data->second->thread_aware_lb_ != nullptr) {
    RETURN_IF_NOT_OK(cluster_data->second->thread_aware_lb_->initialize());
  }

  // When enabled, per-priority updates that arrive during a main-thread batch host update are
  // accumulated and posted to the worker threads as a single batched update at the end of the
  // batch (see the callbacks below). This is captured once here so the member and priority update
  // callbacks agree, and so it stays consistent with the thread-aware load balancer, which reads
  // the same flag in its initialize() above.
  const bool batch_aware_update =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_batch_aware_update");
  ClusterData& cluster_data_ref = *cluster_data->second;

  // Now setup for cross-thread updates.
  // This is used by cluster types such as EDS clusters to drain the connection pools of removed
  // hosts.
  cluster_data->second->member_update_cb_ = cluster.prioritySet().addMemberUpdateCb(
      [&cluster, &cluster_data_ref, this](const HostVector&, const HostVector& hosts_removed) {
        // If per-priority updates were accumulated during a main-thread batch host update (see the
        // priority update callback below), post them to the worker threads now as a single batched
        // update. This MemberUpdateCb fires once at the end of the batch, after the thread-aware
        // load balancer's own end-of-batch callback (registered earlier) has rebuilt its factory,
        // so workers never snapshot a stale factory. Posting here, before the connection draining
        // below, preserves the membership-update-then-drain ordering of the non-batch path.
        auto& pending = cluster_data_ref.pending_update_params_;
        if (!pending.per_priority_update_params_.empty()) {
          cm_stats_.cluster_updated_.inc();
          postThreadLocalClusterUpdate(cluster_data_ref, std::move(pending));
          pending.per_priority_update_params_.clear();
        }

        if (cluster.info()->lbConfig().close_connections_on_host_set_change()) {
          for (const auto& host_set : cluster.prioritySet().hostSetsPerPriority()) {
            // This will drain all tcp and http connection pools.
            postThreadLocalRemoveHosts(cluster, host_set->hosts());
          }
        } else {
          // TODO(snowp): Should this be subject to merge windows?

          // Whenever hosts are removed from the cluster, we make each TLS cluster drain it's
          // connection pools for the removed hosts. If `close_connections_on_host_set_change` is
          // enabled, this case will be covered by first `if` statement, where all
          // connection pools are drained.
          if (!hosts_removed.empty()) {
            postThreadLocalRemoveHosts(cluster, hosts_removed);
          }
        }
      });

  // This is used by cluster types such as EDS clusters to update the cluster
  // without draining the cluster.
  cluster_data->second->priority_update_cb_ = cluster.prioritySet().addPriorityUpdateCb(
      [&cm_cluster, &cluster, &cluster_data_ref, batch_aware_update,
       this](uint32_t priority, const HostVector& hosts_added, const HostVector& hosts_removed) {
        // This fires when a cluster is about to have an updated member set. We need to send this
        // out to all of the thread local configurations.

        // Should we save this update and merge it with other updates?
        //
        // Note that we can only _safely_ merge updates that have no added/removed hosts. That is,
        // only those updates that signal a change in host healthcheck state, weight or metadata.
        //
        // We've discussed merging updates related to hosts being added/removed, but it's really
        // tricky to merge those given that downstream consumers of these updates expect to see the
        // full list of updates, not a condensed one. This is because they use the broadcasted
        // HostSharedPtrs within internal maps to track hosts. If we fail to broadcast the entire
        // list of removals, these maps will leak those HostSharedPtrs.
        //
        // See https://github.com/envoyproxy/envoy/pull/3941 for more context.
        bool scheduled = false;
        const auto merge_timeout = PROTOBUF_GET_MS_OR_DEFAULT(
            cm_cluster.cluster().info()->lbConfig(), update_merge_window, 1000);

        // If batch-aware updates are enabled, accumulate this per-priority update instead of
        // posting it now. The whole batch is posted to the worker threads as a single update at the
        // end of the batch, from the member update callback above. This avoids one cross-thread
        // post per priority and, paired with the thread-aware load balancer deferring its factory
        // rebuild to the end of the batch, ensures workers never observe a partially-updated
        // cluster.
        if (batch_aware_update) {
          // If there are any hosts added or removed, or if the cluster is currently in a batch
          // update, we cannot merge this update with any other updates.
          const bool is_mergeable = hosts_added.empty() && hosts_removed.empty() &&
                                    !cluster.prioritySet().batchUpdateActive();

          if (merge_timeout > 0) {
            scheduled = scheduleUpdate(cm_cluster, priority, is_mergeable, merge_timeout);
          }

          if (!scheduled) {
            // If this update was not scheduled for later, then we push it to the pending update
            // params so that it will be delivered to the worker threads at the following member
            // update callback. If we are in a batch update, the member update callback will be
            // called at the end of the batch. If we are not in a batch update, the member update
            // callback will be called after the priority update callback.
            cluster_data_ref.pending_update_params_.per_priority_update_params_.emplace_back(
                priority, hosts_added, hosts_removed);
          }
          return;
        }

        // Remember: we only merge updates with no adds/removes — just hc/weight/metadata changes.
        const bool is_mergeable = hosts_added.empty() && hosts_removed.empty();

        if (merge_timeout > 0) {
          // If this is not mergeable, we should cancel any scheduled updates since
          // we'll deliver it immediately.
          scheduled = scheduleUpdate(cm_cluster, priority, is_mergeable, merge_timeout);
        }

        // If an update was not scheduled for later, deliver it immediately.
        if (!scheduled) {
          cm_stats_.cluster_updated_.inc();
          postThreadLocalClusterUpdate(
              cm_cluster, ThreadLocalClusterUpdateParams(priority, hosts_added, hosts_removed));
        }
      });

  // Finally, post updates cross-thread so the per-thread load balancers are ready. First we
  // populate any update information that may be available after cluster init.
  ThreadLocalClusterUpdateParams params;
  for (auto& host_set : cluster.prioritySet().hostSetsPerPriority()) {
    if (host_set->hosts().empty()) {
      continue;
    }
    params.per_priority_update_params_.emplace_back(host_set->priority(), host_set->hosts(),
                                                    HostVector{});
  }
  // NOTE: In all cases *other* than the local cluster, this is when a cluster is added/updated
  // The local cluster must currently be statically defined and must exist prior to other
  // clusters being added/updated. We could gate the below update on hosts being available on
  // the cluster or the cluster not already existing, but the special logic is not worth it.
  postThreadLocalClusterUpdate(cm_cluster, std::move(params));
  return absl::OkStatus();
}

bool ClusterManagerImpl::scheduleUpdate(ClusterManagerCluster& cluster, uint32_t priority,
                                        bool mergeable, const uint64_t timeout) {
  // Find pending updates for this cluster.
  auto& updates_by_prio = updates_map_[cluster.cluster().info()->name()];
  if (!updates_by_prio) {
    updates_by_prio = std::make_unique<PendingUpdatesByPriorityMap>();
  }

  // Find pending updates for this priority.
  auto& updates = (*updates_by_prio)[priority];
  if (!updates) {
    updates = std::make_unique<PendingUpdates>();
  }

  // Has an update_merge_window gone by since the last update? If so, don't schedule
  // the update so it can be applied immediately. Ditto if this is not a mergeable update.
  const auto delta = time_source_.monotonicTime() - updates->last_updated_;
  const uint64_t delta_ms = std::chrono::duration_cast<std::chrono::milliseconds>(delta).count();
  const bool out_of_merge_window = delta_ms > timeout;
  if (out_of_merge_window || !mergeable) {
    // If there was a pending update, we cancel the pending merged update.
    //
    // Note: it's possible that even though we are outside of a merge window (delta_ms > timeout),
    // a timer is enabled. This race condition is fine, since we'll disable the timer here and
    // deliver the update immediately.

    // Why wasn't the update scheduled for later delivery? We keep some stats that are helpful
    // to understand why merging did not happen. There's 2 things we are tracking here:

    // 1) Was this update out of a merge window?
    if (mergeable && out_of_merge_window) {
      cm_stats_.update_out_of_merge_window_.inc();
    }

    // 2) Were there previous updates that we are cancelling (and delivering immediately)?
    if (updates->disableTimer()) {
      cm_stats_.update_merge_cancelled_.inc();
    }

    updates->last_updated_ = time_source_.monotonicTime();
    return false;
  }

  // If there's no timer, create one.
  if (updates->timer_ == nullptr) {
    updates->timer_ = dispatcher_.createTimer([this, &cluster, priority, &updates]() -> void {
      applyUpdates(cluster, priority, *updates);
    });
  }

  // Ensure there's a timer set to deliver these updates.
  if (!updates->timer_->enabled()) {
    updates->enableTimer(timeout);
  }

  return true;
}

void ClusterManagerImpl::applyUpdates(ClusterManagerCluster& cluster, uint32_t priority,
                                      PendingUpdates& updates) {
  // Deliver pending updates.

  // Remember that these merged updates are _only_ for updates related to
  // HC/weight/metadata changes. That's why added/removed are empty. All
  // adds/removals were already immediately broadcasted.
  static const HostVector hosts_added;
  static const HostVector hosts_removed;

  postThreadLocalClusterUpdate(
      cluster, ThreadLocalClusterUpdateParams(priority, hosts_added, hosts_removed));

  cm_stats_.cluster_updated_via_merge_.inc();
  updates.last_updated_ = time_source_.monotonicTime();
}

absl::StatusOr<bool>
ClusterManagerImpl::addOrUpdateCluster(const envoy::config::cluster::v3::Cluster& cluster,
                                       absl::string_view version_info,
                                       const bool avoid_cds_removal) {
  // First we need to see if this new config is new or an update to an existing dynamic cluster.
  // We don't allow updates to statically configured clusters in the main configuration. We check
  // both the warming clusters and the active clusters to see if we need an update or the update
  // should be blocked.
  const std::string& cluster_name = cluster.name();
  const auto existing_active_cluster = active_clusters_.find(cluster_name);
  const auto existing_warming_cluster = warming_clusters_.find(cluster_name);
  // Each check below compares the serialized config first, so MessageUtil::hash() only runs for a
  // new config or one whose bytes differ from the cluster it is compared with.
  const uint64_t serialized_hash =
      HashUtil::xxHash64(MessageUtil::serializeDeterministically(cluster));
  std::optional<uint64_t> new_hash;
  const auto block_update = [&cluster, serialized_hash, &new_hash](ClusterData& cluster_data) {
    if (cluster_data.serialized_config_hash_ == serialized_hash) {
      return true;
    }
    if (!new_hash.has_value()) {
      new_hash = MessageUtil::hash(cluster);
    }
    if (!cluster_data.blockUpdate(*new_hash)) {
      return false;
    }
    // Storing the hash of these bytes lets the next push of the same bytes skip
    // MessageUtil::hash(). A blocked update brings new bytes when the cluster is static, or when
    // MessageUtil::hash() finds the config equal although its bytes differ, for example on a
    // full-proto build when the sender re-encodes an Any payload with its map entries in another
    // order after a restart or an upgrade. Without this, every later push of these bytes would pay
    // for both hashes, which costs more than MessageUtil::hash() alone. A sender that re-encodes on
    // every push pays for both anyway.
    cluster_data.serialized_config_hash_ = serialized_hash;
    return true;
  };
  if (existing_warming_cluster != warming_clusters_.end()) {
    // If the cluster is the same as the warming cluster of the same name, block the update.
    if (block_update(*existing_warming_cluster->second)) {
      return false;
    }
    // NB: https://github.com/envoyproxy/envoy/issues/14598
    // Always proceed if the cluster is different from the existing warming cluster.
  } else if (existing_active_cluster != active_clusters_.end() &&
             block_update(*existing_active_cluster->second)) {
    // If there's no warming cluster of the same name, and if the cluster is the same as the active
    // cluster of the same name, block the update.
    return false;
  }
  if (!new_hash.has_value()) {
    new_hash = MessageUtil::hash(cluster);
  }

  if (existing_active_cluster != active_clusters_.end() ||
      existing_warming_cluster != warming_clusters_.end()) {
    if (existing_active_cluster != active_clusters_.end()) {
      // The following init manager remove call is a NOP in the case we are already initialized.
      // It's just kept here to avoid additional logic.
      init_helper_.removeCluster(*existing_active_cluster->second);
    }
    cm_stats_.cluster_modified_.inc();
  } else {
    cm_stats_.cluster_added_.inc();
  }

  // There are two discrete paths here depending on when we are adding/updating a cluster.
  // 1) During initial server load we use the init manager which handles complex logic related to
  //    primary/secondary init, static/CDS init, warming all clusters, etc.
  // 2) After initial server load, we handle warming independently for each cluster in the warming
  //    map.
  // Note: It's likely possible that all warming logic could be centralized in the init manager, but
  //       a decision was made to split the logic given how complex the init manager already is. In
  //       the future we may decide to undergo a refactor to unify the logic but the effort/risk to
  //       do that right now does not seem worth it given that the logic is generally pretty clean
  //       and easy to understand.
  const bool all_clusters_initialized =
      init_helper_.state() == ClusterManagerInitHelper::State::AllClustersInitialized;
  // Preserve the previous cluster data to avoid early destroy. The same cluster should be added
  // before destroy to avoid early initialization complete.
  auto status_or_cluster =
      loadCluster(cluster, *new_hash, serialized_hash, std::string(version_info),
                  /*added_via_api=*/true,
                  /*required_for_ads=*/false, warming_clusters_, avoid_cds_removal);
  RETURN_IF_NOT_OK_REF(status_or_cluster.status());
  const ClusterDataPtr previous_cluster = std::move(status_or_cluster.value());
  auto& cluster_entry = warming_clusters_.at(cluster_name);
  cluster_entry->cluster_->info()->configUpdateStats().warming_state_.set(1);
  if (!all_clusters_initialized) {
    ENVOY_LOG(debug, "add/update cluster {} during init", cluster_name);
    init_helper_.addCluster(*cluster_entry);
  } else {
    ENVOY_LOG(debug, "add/update cluster {} starting warming", cluster_name);
    cluster_entry->cluster_->initialize([this, cluster_name] {
      ENVOY_LOG(debug, "warming cluster {} complete", cluster_name);
      auto state_changed_cluster_entry = warming_clusters_.find(cluster_name);
      state_changed_cluster_entry->second->cluster_->info()->configUpdateStats().warming_state_.set(
          0);
      return onClusterInit(*state_changed_cluster_entry->second);
    });
  }

  return true;
}

void ClusterManagerImpl::clusterWarmingToActive(const std::string& cluster_name) {
  auto warming_it = warming_clusters_.find(cluster_name);
  ASSERT(warming_it != warming_clusters_.end());

  // If the cluster is being updated, we need to cancel any pending merged updates.
  // Otherwise, applyUpdates() will fire with a dangling cluster reference.
  updates_map_.erase(cluster_name);

  // Move the new ClusterData into active and erase from warming before destroying the old
  // active ClusterData.
  ClusterDataPtr new_data = std::move(warming_it->second);
  warming_clusters_.erase(warming_it);
  ClusterDataPtr old_active = std::exchange(active_clusters_[cluster_name], std::move(new_data));
  // old_active is destroyed here, after both maps are consistent.
}

bool ClusterManagerImpl::removeCluster(absl::string_view cluster_name, const bool remove_ignored) {
  bool removed = false;
  auto existing_active_cluster = active_clusters_.find(cluster_name);
  if (existing_active_cluster != active_clusters_.end() &&
      existing_active_cluster->second->added_via_api_ &&
      (!existing_active_cluster->second->avoid_cds_removal_ || remove_ignored)) {
    removed = true;
    init_helper_.removeCluster(*existing_active_cluster->second);
    active_clusters_.erase(existing_active_cluster);

    ENVOY_LOG(debug, "removing cluster {}", cluster_name);
    tls_.runOnAllThreads([cluster_name = std::string(cluster_name)](
                             OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
      ASSERT(cluster_manager->thread_local_clusters_.contains(cluster_name) ||
             cluster_manager->thread_local_deferred_clusters_.contains(cluster_name));
      ENVOY_LOG(debug, "removing TLS cluster {}", cluster_name);
      for (auto cb_it = cluster_manager->update_callbacks_.begin();
           cb_it != cluster_manager->update_callbacks_.end();) {
        // The current callback may remove itself from the list, so a handle for
        // the next item is fetched before calling the callback.
        auto curr_cb_it = cb_it;
        ++cb_it;
        (*curr_cb_it)->onClusterRemoval(cluster_name);
      }
      cluster_manager->thread_local_clusters_.erase(cluster_name);
      cluster_manager->thread_local_deferred_clusters_.erase(cluster_name);
      cluster_manager->http_conn_pool_params_.erase(cluster_name);
      cluster_manager->local_stats_.clusters_inflated_.set(
          cluster_manager->thread_local_clusters_.size());
    });
    cluster_initialization_map_.erase(cluster_name);
  }

  auto existing_warming_cluster = warming_clusters_.find(cluster_name);
  if (existing_warming_cluster != warming_clusters_.end() &&
      existing_warming_cluster->second->added_via_api_ &&
      (!existing_warming_cluster->second->avoid_cds_removal_ || remove_ignored)) {
    removed = true;
    init_helper_.removeCluster(*existing_warming_cluster->second);
    warming_clusters_.erase(existing_warming_cluster);
    cds_pauses_.erase(cluster_name);
    ENVOY_LOG(info, "removing warming cluster {}", cluster_name);
  }

  if (removed) {
    cm_stats_.cluster_removed_.inc();
    updateClusterCounts();
    // Cancel any pending merged updates.
    updates_map_.erase(cluster_name);
  }

  return removed;
}

absl::StatusOr<ClusterManagerImpl::ClusterDataPtr> ClusterManagerImpl::loadCluster(
    const envoy::config::cluster::v3::Cluster& cluster, const uint64_t cluster_hash,
    const uint64_t serialized_cluster_hash, const std::string& version_info, bool added_via_api,
    const bool required_for_ads, ClusterMap& cluster_map, const bool avoid_cds_removal) {
  absl::StatusOr<std::pair<ClusterSharedPtr, ThreadAwareLoadBalancerPtr>>
      new_cluster_pair_or_error =
          factory_.clusterFromProto(cluster, outlier_event_logger_, added_via_api);

  if (!new_cluster_pair_or_error.ok()) {
    return absl::InvalidArgumentError(new_cluster_pair_or_error.status().message());
  }
  auto& new_cluster = new_cluster_pair_or_error->first;
  auto& lb = new_cluster_pair_or_error->second;
  Cluster& cluster_reference = *new_cluster;

  const auto cluster_info = cluster_reference.info();

  if (!added_via_api) {
    if (cluster_map.find(cluster_info->name()) != cluster_map.end()) {
      return absl::InvalidArgumentError(
          fmt::format("cluster manager: duplicate cluster '{}'", cluster_info->name()));
    }
  }

  // Check if the cluster provided load balancing policy is used. We need handle it as special
  // case.
  TypedLoadBalancerFactory& typed_lb_factory = cluster_info->loadBalancerFactory();
  const bool cluster_provided_lb =
      typed_lb_factory.name() == "envoy.load_balancing_policies.cluster_provided";

  if (cluster_provided_lb && lb == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("cluster manager: cluster provided LB specified but cluster "
                    "'{}' did not provide one. Check cluster documentation.",
                    cluster_info->name()));
  }
  if (!cluster_provided_lb && lb != nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("cluster manager: cluster provided LB not specified but cluster "
                    "'{}' provided one. Check cluster documentation.",
                    cluster_info->name()));
  }

  if (new_cluster->healthChecker() != nullptr) {
    new_cluster->healthChecker()->addHostCheckCompleteCb(
        [this](HostSharedPtr host, HealthTransition changed_state, HealthState) {
          if (changed_state != HealthTransition::Changed) {
            return;
          }
          if (host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC)) {
            postThreadLocalHealthFailure(host);
          } else if (host->coarseHealth() == Host::Health::Healthy) {
            postThreadLocalHealthRecovery(host);
          }
        });
  }

  if (new_cluster->outlierDetector() != nullptr) {
    new_cluster->outlierDetector()->addChangedStateCb([this](HostSharedPtr host) {
      if (host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
        ENVOY_LOG_EVENT(debug, "outlier_detection_ejection",
                        "host {} in cluster {} was ejected by the outlier detector",
                        host->address()->asStringView(), host->cluster().name());
        postThreadLocalHealthFailure(host);
      } else if (host->coarseHealth() == Host::Health::Healthy) {
        postThreadLocalHealthRecovery(host);
      }
    });
  }
  Protobuf::Any cluster_any;
  MessageUtil::packFrom(cluster_any, cluster);
  ClusterDataPtr result;
  auto cluster_entry_it = cluster_map.find(cluster_info->name());
  if (cluster_entry_it != cluster_map.end()) {
    result = std::exchange(
        cluster_entry_it->second,
        std::make_unique<ClusterData>(std::move(cluster_any), cluster_hash, serialized_cluster_hash,
                                      version_info, added_via_api, required_for_ads,
                                      std::move(new_cluster), time_source_, avoid_cds_removal));
  } else {
    bool inserted = false;
    std::tie(cluster_entry_it, inserted) = cluster_map.emplace(
        cluster_info->name(),
        std::make_unique<ClusterData>(std::move(cluster_any), cluster_hash, serialized_cluster_hash,
                                      version_info, added_via_api, required_for_ads,
                                      std::move(new_cluster), time_source_, avoid_cds_removal));
    ASSERT(inserted);
  }

  if (cluster_provided_lb) {
    cluster_entry_it->second->thread_aware_lb_ = std::move(lb);
  } else {
    cluster_entry_it->second->thread_aware_lb_ =
        typed_lb_factory.create(cluster_info->loadBalancerConfig(), *cluster_info,
                                cluster_reference.prioritySet(), runtime_, random_, time_source_);
  }

  updateCdsPause(*cluster_entry_it->second);
  updateClusterCounts();
  return result;
}

void ClusterManagerImpl::updateCdsPause(const ClusterData& cluster_data) {
  if (init_helper_.state() != ClusterManagerInitHelper::State::AllClustersInitialized ||
      shutdown_ || !xds_manager_.adsMux()) {
    return;
  }
  const auto& name = cluster_data.cluster_->info()->name();
  if (!cluster_data.cluster_->info()->waitForWarmOnInit()) {
    cds_pauses_.erase(name);
  } else if (!cds_pauses_.contains(name)) {
    cds_pauses_.emplace(
        name, xds_manager_.pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()));
  }
}

void ClusterManagerImpl::updateClusterCounts() {
  // This implements a control flow mechanism that can be used by an ADS implementation to
  // properly sequence CDS and RDS updates. It is not enforcing on ADS. ADS can use it to
  // detect when a previously sent cluster becomes warm before sending routes that depend on it.
  // This can improve incidence of HTTP 503 responses from Envoy when a route is used before
  // its supporting cluster is ready.
  //
  // We achieve that by leaving CDS in the paused state as long as there is at least one
  // warming cluster that has not opted out of CDS gating (wait_for_warm_on_init: true).
  // CDS pause handles are acquired per-cluster via updateCdsPause(), called from loadCluster().
  // Once all blocking clusters are warmed up, CDS is resumed and ACK is sent to ADS, providing
  // a signal to ADS to proceed with RDS updates.
  //
  cm_stats_.active_clusters_.set(active_clusters_.size());
  cm_stats_.warming_clusters_.set(warming_clusters_.size());
}

ThreadLocalCluster* ClusterManagerImpl::getThreadLocalCluster(absl::string_view cluster) {
  ThreadLocalClusterManagerImpl& cluster_manager = *tls_;
  if (OptRef<ThreadLocalClusterManagerImpl::ClusterEntry> entry =
          cluster_manager.getClusterEntry(cluster);
      entry.has_value()) {
    return entry.ptr();
  }
  return cluster_manager.initializeClusterInlineIfExists(cluster);
}

void ClusterManagerImpl::maybePreconnect(
    ThreadLocalClusterManagerImpl::ClusterEntry& cluster_entry,
    const ClusterConnectivityState& state,
    std::function<ConnectionPool::Instance*()> pick_preconnect_pool) {
  auto peekahead_ratio = cluster_entry.info()->peekaheadRatio();
  if (peekahead_ratio <= 1.0) {
    return;
  }

  // 3 here is arbitrary. Just as in ConnPoolImplBase::tryCreateNewConnections
  // we want to limit the work which can be done on any given preconnect attempt.
  for (int i = 0; i < 3; ++i) {
    // See if adding this one new connection
    // would put the cluster over desired capacity. If so, stop preconnecting.
    //
    // We anticipate the incoming stream here, because maybePreconnect is called
    // before a new stream is established.
    if (!ConnectionPool::ConnPoolImplBase::shouldConnect(
            state.pending_streams_, state.active_streams_,
            state.connecting_and_connected_stream_capacity_, peekahead_ratio, true)) {
      return;
    }
    ConnectionPool::Instance* preconnect_pool = pick_preconnect_pool();
    if (!preconnect_pool || !preconnect_pool->maybePreconnect(peekahead_ratio)) {
      // Given that the next preconnect pick may be entirely different, we could
      // opt to try again even if the first preconnect fails. Err on the side of
      // caution and wait for the next attempt.
      return;
    }
  }
}

std::optional<HttpPoolData>
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::httpConnPool(
    HostConstSharedPtr host, ResourcePriority priority, std::optional<Http::Protocol> protocol,
    LoadBalancerContext* context) {
  // Select a host and create a connection pool for it if it does not already exist.
  if (!host) {
    return std::nullopt;
  }

  // Right now, HTTP, HTTP/2 and ALPN pools are considered separate.
  // We could do better here, and always use the ALPN pool and simply make sure
  // we end up on a connection of the correct protocol, but for simplicity we're
  // starting with something simpler.
  auto upstream_protocols = host->cluster().upstreamHttpProtocol(protocol);
  std::vector<uint8_t> hash_key;
  hash_key.reserve(upstream_protocols.size());
  for (auto upstream_protocol : upstream_protocols) {
    hash_key.push_back(uint8_t(upstream_protocol));
  }

  Network::Socket::OptionsSharedPtr upstream_options = std::make_shared<Network::Socket::Options>();
  if (context != nullptr) {
    // Inherit socket options from downstream connection, if set.
    if (context->downstreamConnection() != nullptr) {
      addOptionsIfNotNull(upstream_options, context->downstreamConnection()->socketOptions());
    }
    addOptionsIfNotNull(upstream_options, context->upstreamSocketOptions());
  }
  for (const auto& option : *upstream_options) {
    option->hashKey(hash_key);
  }

  Network::TransportSocketOptionsConstSharedPtr transport_socket_options;
  if (context != nullptr && context->upstreamTransportSocketOptions() != nullptr) {
    host->transportSocketFactory().hashKey(hash_key, context->upstreamTransportSocketOptions());
    transport_socket_options = context->upstreamTransportSocketOptions();
  }

  // If configured, use the downstream connection id in pool hash key
  if (cluster_info_->connectionPoolPerDownstreamConnection() && context != nullptr &&
      context->downstreamConnection() != nullptr) {
    context->downstreamConnection()->hashKey(hash_key);
  }

  HttpConnPoolParams params(hash_key, upstream_options->empty() ? nullptr : upstream_options,
                            transport_socket_options, protocol, priority);
  auto pool = httpConnPoolImpl(host, params);
  if (pool == nullptr) {
    return std::nullopt;
  }
  if (!cluster_info_->connectionPoolPerDownstreamConnection()) {
    if (maybeAddHttpConnPoolParams(params)) {
      const bool eager_floor =
          cluster_info_->eagerPreconnectFloor() > 0 &&
          Runtime::runtimeFeatureEnabled("envoy.reloadable_features.eager_preconnect_floor");
      if (eager_floor) {
        maybeBootstrapPreconnectFloor(params);
        parent_.parent_.dispatcher_.post(
            [cm = &parent_.parent_, cluster_name = std::string(cluster_info_->name()), params]() {
              cm->postThreadLocalHttpConnPoolUsed(cluster_name, params);
            });
      }
    }
  }

  HttpPoolData data(
      [this, context, params]() -> void {
        // Now that a new stream is being established, attempt to preconnect.
        maybePreconnect(*this, parent_.cluster_manager_state_, [this, context, params]() {
          HostConstSharedPtr peek_host = peekAnotherHost(context);
          return peek_host ? httpConnPoolImpl(peek_host, params) : nullptr;
        });
      },
      pool);
  return data;
}

std::optional<TcpPoolData>
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::tcpConnPool(
    HostConstSharedPtr host, ResourcePriority priority, LoadBalancerContext* context) {
  if (!host) {
    return std::nullopt;
  }
  // Select a host and create a connection pool for it if it does not already exist.
  auto pool = tcpConnPoolImpl(host, priority, context);
  if (pool == nullptr) {
    return std::nullopt;
  }

  TcpPoolData data(
      [this, priority, context]() -> void {
        maybePreconnect(*this, parent_.cluster_manager_state_, [this, &priority, &context]() {
          HostConstSharedPtr peek_host = peekAnotherHost(context);
          return peek_host ? tcpConnPoolImpl(peek_host, priority, context) : nullptr;
        });
      },
      pool);
  return data;
}

std::optional<TcpPoolData>
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::tcpConnPool(
    ResourcePriority priority, LoadBalancerContext* context) {
  HostConstSharedPtr host = LoadBalancer::onlyAllowSynchronousHostSelection(chooseHost(context));
  if (!host) {
    return std::nullopt;
  }
  return tcpConnPool(host, priority, context);
}

void ClusterManagerImpl::drainConnections(absl::string_view cluster,
                                          DrainConnectionsHostPredicate predicate) {
  ENVOY_LOG_EVENT(debug, "drain_connections_call", "drainConnections called for cluster {}",
                  cluster);
  tls_.runOnAllThreads([cluster = std::string(cluster),
                        predicate](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    auto cluster_entry = cluster_manager->getClusterEntry(cluster);
    if (cluster_entry.has_value()) {
      cluster_entry->drainConnPools(predicate,
                                    ConnectionPool::DrainBehavior::DrainExistingConnections);
    }
  });
}

void ClusterManagerImpl::drainConnections(DrainConnectionsHostPredicate predicate,
                                          ConnectionPool::DrainBehavior drain_behavior) {
  ENVOY_LOG_EVENT(debug, "drain_connections_call_for_all_clusters",
                  "drainConnections called for all clusters");
  tls_.runOnAllThreads(
      [predicate, drain_behavior](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
        for (const auto& cluster_entry : cluster_manager->thread_local_clusters_) {
          cluster_entry.second->drainConnPools(predicate, drain_behavior);
        }
      });
}

void ClusterManagerImpl::drainOrCloseConnPools(DrainConnectionsPoolPredicate predicate,
                                               ConnectionPool::DrainBehavior drain_behavior) {
  ENVOY_LOG_EVENT(debug, "drain_connections_by_pool_predicate",
                  "drainOrCloseConnPools called with pool predicate");
  tls_.runOnAllThreads(
      [predicate, drain_behavior](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
        cluster_manager->drainOrCloseConnPools(predicate, drain_behavior);
      });
}

absl::Status ClusterManagerImpl::checkActiveStaticCluster(absl::string_view cluster) {
  const auto& it = active_clusters_.find(cluster);
  if (it == active_clusters_.end()) {
    return absl::InvalidArgumentError(fmt::format("Unknown gRPC client cluster '{}'", cluster));
  }
  if (it->second->added_via_api_) {
    return absl::InvalidArgumentError(
        fmt::format("gRPC client cluster '{}' is not static", cluster));
  }
  return absl::OkStatus();
}

void ClusterManagerImpl::postThreadLocalRemoveHosts(const Cluster& cluster,
                                                    const HostVector& hosts_removed) {
  // Drain the connection pools for the given hosts. For deferred clusters have
  // been created.
  tls_.runOnAllThreads([name = cluster.info()->name(),
                        hosts_removed](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    cluster_manager->removeHosts(name, hosts_removed);
  });
}

bool ClusterManagerImpl::deferralIsSupportedForCluster(
    const ClusterInfoConstSharedPtr& info) const {
  if (!deferred_cluster_creation_) {
    return false;
  }

  // Certain cluster types are unsupported for deferred initialization.
  // We need to check both the `clusterType()` (preferred) falling back to
  // the `type()` due to how custom clusters were added leveraging an any
  // config.
  if (auto custom_cluster_type = info->clusterType(); custom_cluster_type.has_value()) {
    // TODO(kbaichoo): make it configurable what custom types are supported?
    static const std::array<std::string, 4> supported_well_known_cluster_types = {
        "envoy.clusters.aggregate", "envoy.cluster.eds", "envoy.clusters.redis",
        "envoy.cluster.static"};
    if (std::find(supported_well_known_cluster_types.begin(),
                  supported_well_known_cluster_types.end(),
                  custom_cluster_type->name()) == supported_well_known_cluster_types.end()) {
      return false;
    }

  } else {
    // Check DiscoveryType instead.
    static constexpr std::array<envoy::config::cluster::v3::Cluster::DiscoveryType, 2>
        supported_cluster_types = {envoy::config::cluster::v3::Cluster::EDS,
                                   envoy::config::cluster::v3::Cluster::STATIC};
    if (std::find(supported_cluster_types.begin(), supported_cluster_types.end(), info->type()) ==
        supported_cluster_types.end()) {
      return false;
    }
  }

  return true;
}

void ClusterManagerImpl::postThreadLocalClusterUpdate(ClusterManagerCluster& cm_cluster,
                                                      ThreadLocalClusterUpdateParams&& params) {
  bool add_or_update_cluster = false;
  if (!cm_cluster.addedOrUpdated()) {
    add_or_update_cluster = true;
    cm_cluster.setAddedOrUpdated();
  }

  LoadBalancerFactorySharedPtr load_balancer_factory;
  HostSetFactory host_set_factory = nullptr;
  if (add_or_update_cluster) {
    load_balancer_factory = cm_cluster.loadBalancerFactory();
    host_set_factory = hostSetFactoryOf(cm_cluster.cluster());
  }

  for (auto& per_priority : params.per_priority_update_params_) {
    const auto& host_set =
        cm_cluster.cluster().prioritySet().hostSetsPerPriority()[per_priority.priority_];
    // A persistent host set hands workers its partitions instead of building flat vectors.
    if (auto snapshot = host_set->snapshot(); snapshot != nullptr) {
      per_priority.update_hosts_params_ =
          HostSetImpl::snapshotUpdateHostsParams(std::move(snapshot));
    } else {
      per_priority.update_hosts_params_ = HostSetImpl::updateHostsParams(*host_set);
    }
    per_priority.locality_weights_ = host_set->localityWeights();
    per_priority.weighted_priority_health_ = host_set->weightedPriorityHealth();
    per_priority.overprovisioning_factor_ = host_set->overprovisioningFactor();
  }

  HostLookupMapConstSharedPtr host_map = cm_cluster.cluster().prioritySet().crossPriorityHostMap();

  // When enabled, a multi-priority update is applied to each worker thread's priority set as a
  // single batch (see ClusterEntry::updateHosts()) so the worker-local load balancer rebuilds
  // once for the whole update instead of once per priority. Captured once here so all worker
  // threads make the same decision for this update.
  const bool enable_batch_aware_update =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_batch_aware_update");

  if (pending_cluster_creations_.erase(cm_cluster.cluster().info()->name()) != 0) {
    odcds_discovery_stats_.discovery_success_.inc();
  }

  const UnitFloat drop_overload = cm_cluster.cluster().dropOverload();
  const std::string drop_category = cm_cluster.cluster().dropCategory();
  // Populate the cluster initialization object based on this update.
  ClusterInitializationObjectConstSharedPtr cluster_initialization_object =
      addOrUpdateClusterInitializationObjectIfSupported(
          params, cm_cluster.cluster().info(), load_balancer_factory,
          hostSetFactoryOf(cm_cluster.cluster()), host_map, drop_overload, drop_category);

  tls_.runOnAllThreads([info = cm_cluster.cluster().info(), params = std::move(params),
                        add_or_update_cluster, load_balancer_factory, host_set_factory,
                        map = std::move(host_map),
                        cluster_initialization_object = std::move(cluster_initialization_object),
                        drop_overload, drop_category = std::move(drop_category),
                        enable_batch_aware_update](
                           OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    ASSERT(cluster_manager.has_value(),
           "Expected the ThreadLocalClusterManager to be set during ClusterManagerImpl creation.");

    // Cluster Manager here provided by the particular thread, it will provide
    // this allowing to make the relevant change.
    if (const bool defer_unused_clusters =
            cluster_initialization_object != nullptr &&
            !cluster_manager->thread_local_clusters_.contains(info->name()) &&
            !Envoy::Thread::MainThread::isMainThread();
        defer_unused_clusters) {
      // Save the cluster initialization object.
      ENVOY_LOG(debug, "Deferring add or update for TLS cluster {}", info->name());
      cluster_manager->thread_local_deferred_clusters_[info->name()] =
          cluster_initialization_object;

      // Invoke similar logic of onClusterAddOrUpdate.
      ThreadLocalClusterCommand command = [&cluster_manager,
                                           cluster_name = info->name()]() -> ThreadLocalCluster& {
        // If we have multiple callbacks only the first one needs to use the
        // command to initialize the cluster.
        if (auto existing_cluster_entry = cluster_manager->getClusterEntry(cluster_name);
            existing_cluster_entry.has_value()) {
          return *existing_cluster_entry;
        }

        auto* cluster_entry = cluster_manager->initializeClusterInlineIfExists(cluster_name);
        ASSERT(cluster_entry != nullptr, "Deferred clusters initiailization should not fail.");
        return *cluster_entry;
      };
      for (auto cb_it = cluster_manager->update_callbacks_.begin();
           cb_it != cluster_manager->update_callbacks_.end();) {
        // The current callback may remove itself from the list, so a handle for
        // the next item is fetched before calling the callback.
        auto curr_cb_it = cb_it;
        ++cb_it;
        (*curr_cb_it)->onClusterAddOrUpdate(info->name(), command);
      }

    } else {
      // Broadcast
      ThreadLocalClusterManagerImpl::ClusterEntry* new_cluster = nullptr;
      if (add_or_update_cluster) {
        if (cluster_manager->thread_local_clusters_.contains(info->name())) {
          ENVOY_LOG(debug, "updating TLS cluster {}", info->name());
        } else {
          ENVOY_LOG(debug, "adding TLS cluster {}", info->name());
        }

        new_cluster = new ThreadLocalClusterManagerImpl::ClusterEntry(
            *cluster_manager, info, load_balancer_factory, host_set_factory);
        cluster_manager->thread_local_clusters_[info->name()].reset(new_cluster);
        cluster_manager->local_stats_.clusters_inflated_.set(
            cluster_manager->thread_local_clusters_.size());
      }

      if (cluster_manager->thread_local_clusters_[info->name()]) {
        cluster_manager->thread_local_clusters_[info->name()]->setDropOverload(drop_overload);
        cluster_manager->thread_local_clusters_[info->name()]->setDropCategory(drop_category);
      }
      if (enable_batch_aware_update) {
        // Apply the whole update to the worker thread's priority set as a single batch so the
        // worker-local load balancer coalesces its rebuild across all the updated priorities.
        std::vector<std::reference_wrapper<const ThreadLocalClusterUpdateParams::PerPriority>>
            updates;
        updates.reserve(params.per_priority_update_params_.size());
        for (const auto& per_priority : params.per_priority_update_params_) {
          updates.emplace_back(per_priority);
        }
        cluster_manager->thread_local_clusters_[info->name()]->updateHosts(updates, map);
      } else {
        for (const auto& per_priority : params.per_priority_update_params_) {
          cluster_manager->updateClusterMembership(
              info->name(), per_priority.priority_, per_priority.update_hosts_params_,
              per_priority.locality_weights_, per_priority.hosts_added_,
              per_priority.hosts_removed_, per_priority.weighted_priority_health_,
              per_priority.overprovisioning_factor_, map);
        }
      }

      if (new_cluster != nullptr) {
        ThreadLocalClusterCommand command = [&new_cluster]() -> ThreadLocalCluster& {
          return *new_cluster;
        };
        for (auto cb_it = cluster_manager->update_callbacks_.begin();
             cb_it != cluster_manager->update_callbacks_.end();) {
          // The current callback may remove itself from the list, so a handle for
          // the next item is fetched before calling the callback.
          auto curr_cb_it = cb_it;
          ++cb_it;
          (*curr_cb_it)->onClusterAddOrUpdate(info->name(), command);
        }
      }
    }
  });

  // By this time, the main thread has received the cluster initialization update, so we can start
  // the ADS mux if the ADS mux is dependent on this cluster's initialization.
  if (cm_cluster.requiredForAds() && !ads_mux_initialized_) {
    xds_manager_.adsMux()->start();
    ads_mux_initialized_ = true;
  }
}

ClusterManagerImpl::ClusterInitializationObjectConstSharedPtr
ClusterManagerImpl::addOrUpdateClusterInitializationObjectIfSupported(
    const ThreadLocalClusterUpdateParams& params, ClusterInfoConstSharedPtr cluster_info,
    LoadBalancerFactorySharedPtr load_balancer_factory, HostSetFactory host_set_factory,
    HostLookupMapConstSharedPtr map, UnitFloat drop_overload, absl::string_view drop_category) {
  if (!deferralIsSupportedForCluster(cluster_info)) {
    return nullptr;
  }

  const std::string& cluster_name = cluster_info->name();
  auto entry = cluster_initialization_map_.find(cluster_name);
  // TODO(kbaichoo): if EDS can be configured via cluster_type() then modify the
  // merging logic below.
  //
  // This method may be called multiple times to create multiple ClusterInitializationObject
  // instances for the same cluster. And before the thread local clusters are actually initialized,
  // the new instances will override the old instances in the work threads. But part of data is be
  // created only once, such as load balancer factory. So we should always to merge the new instance
  // with the old one to keep the latest instance have all necessary data.
  //
  // More specifically, this will happen in the following scenarios for now:
  // 1. EDS clusters: the ClusterLoadAssignment of EDS cluster may be updated multiples before
  //   the thread local cluster is initialized.
  // 2. Clusters in the unit tests: the cluster in the unit test may be updated multiples before
  //   the thread local cluster is initialized by calling 'updateHosts' manually.
  const bool should_merge_with_prior_cluster =
      entry != cluster_initialization_map_.end() && entry->second->cluster_info_ == cluster_info;

  if (should_merge_with_prior_cluster) {
    // We need to copy from an existing Cluster Initialization Object. In
    // particular, only update the params with changed priority.
    auto new_initialization_object = std::make_shared<ClusterInitializationObject>(
        entry->second->per_priority_state_, params, std::move(cluster_info),
        load_balancer_factory == nullptr ? entry->second->load_balancer_factory_
                                         : load_balancer_factory,
        host_set_factory, map, drop_overload, drop_category);
    cluster_initialization_map_[cluster_name] = new_initialization_object;
    return new_initialization_object;
  } else {
    // We need to create a fresh Cluster Initialization Object.
    auto new_initialization_object = std::make_shared<ClusterInitializationObject>(
        params, std::move(cluster_info), load_balancer_factory, host_set_factory, map,
        drop_overload, drop_category);
    cluster_initialization_map_[cluster_name] = new_initialization_object;
    return new_initialization_object;
  }
}

OptRef<ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry>
ClusterManagerImpl::ThreadLocalClusterManagerImpl::getClusterEntry(absl::string_view cluster) {
  auto it = thread_local_clusters_.find(cluster);
  if (it == thread_local_clusters_.end() || !it->second) {
    return std::nullopt;
  }
  return *it->second;
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry*
ClusterManagerImpl::ThreadLocalClusterManagerImpl::initializeClusterInlineIfExists(
    absl::string_view cluster) {
  auto entry = thread_local_deferred_clusters_.find(cluster);
  if (entry == thread_local_deferred_clusters_.end()) {
    // Unknown cluster.
    return nullptr;
  }

  // Create the cluster inline.
  const ClusterInitializationObjectConstSharedPtr& initialization_object = entry->second;
  ENVOY_LOG(debug, "initializing TLS cluster {} inline", cluster);
  auto cluster_entry = std::make_unique<ClusterEntry>(*this, initialization_object->cluster_info_,
                                                      initialization_object->load_balancer_factory_,
                                                      initialization_object->host_set_factory_);
  ClusterEntry* cluster_entry_ptr = cluster_entry.get();

  thread_local_clusters_[cluster] = std::move(cluster_entry);
  local_stats_.clusters_inflated_.set(thread_local_clusters_.size());

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_batch_aware_update")) {
    // Apply the whole update to the worker thread's priority set as a single batch so the
    // worker-local load balancer coalesces its rebuild across all the updated priorities.
    std::vector<std::reference_wrapper<const ThreadLocalClusterUpdateParams::PerPriority>> updates;
    updates.reserve(initialization_object->per_priority_state_.size());
    for (const auto& [_, per_priority] : initialization_object->per_priority_state_) {
      updates.emplace_back(per_priority);
    }
    cluster_entry_ptr->updateHosts(updates, initialization_object->cross_priority_host_map_);
  } else {
    for (const auto& [_, per_priority] : initialization_object->per_priority_state_) {
      updateClusterMembership(initialization_object->cluster_info_->name(), per_priority.priority_,
                              per_priority.update_hosts_params_, per_priority.locality_weights_,
                              per_priority.hosts_added_, per_priority.hosts_removed_,
                              per_priority.weighted_priority_health_,
                              per_priority.overprovisioning_factor_,
                              initialization_object->cross_priority_host_map_);
    }
  }
  thread_local_clusters_[cluster]->setDropOverload(initialization_object->drop_overload_);
  thread_local_clusters_[cluster]->setDropCategory(initialization_object->drop_category_);

  // Remove the CIO as we've initialized the cluster.
  thread_local_deferred_clusters_.erase(entry);

  return cluster_entry_ptr;
}

ClusterManagerImpl::ClusterInitializationObject::ClusterInitializationObject(
    const ThreadLocalClusterUpdateParams& params, ClusterInfoConstSharedPtr cluster_info,
    LoadBalancerFactorySharedPtr load_balancer_factory, HostSetFactory host_set_factory,
    HostLookupMapConstSharedPtr map, UnitFloat drop_overload, absl::string_view drop_category)
    : cluster_info_(std::move(cluster_info)), load_balancer_factory_(load_balancer_factory),
      host_set_factory_(host_set_factory), cross_priority_host_map_(map),
      drop_overload_(drop_overload), drop_category_(drop_category) {
  // Copy the update since the map is empty.
  for (const auto& update : params.per_priority_update_params_) {
    per_priority_state_.emplace(update.priority_, update);
  }
}

ClusterManagerImpl::ClusterInitializationObject::ClusterInitializationObject(
    const absl::flat_hash_map<int, ThreadLocalClusterUpdateParams::PerPriority>& per_priority_state,
    const ThreadLocalClusterUpdateParams& update_params, ClusterInfoConstSharedPtr cluster_info,
    LoadBalancerFactorySharedPtr load_balancer_factory, HostSetFactory host_set_factory,
    HostLookupMapConstSharedPtr map, UnitFloat drop_overload, absl::string_view drop_category)
    : per_priority_state_(per_priority_state), cluster_info_(std::move(cluster_info)),
      load_balancer_factory_(load_balancer_factory), host_set_factory_(host_set_factory),
      cross_priority_host_map_(map), drop_overload_(drop_overload), drop_category_(drop_category) {

  // Because EDS Clusters receive the entire ClusterLoadAssignment but only
  // provides the delta we must process the hosts_added and hosts_removed and
  // not simply overwrite with hosts added.
  for (const auto& update : update_params.per_priority_update_params_) {
    auto it = per_priority_state_.find(update.priority_);
    if (it != per_priority_state_.end()) {
      auto& priority_state = it->second;
      // Merge the two per_priorities.
      priority_state.update_hosts_params_ = update.update_hosts_params_;
      priority_state.locality_weights_ = update.locality_weights_;
      priority_state.weighted_priority_health_ = update.weighted_priority_health_;
      priority_state.overprovisioning_factor_ = update.overprovisioning_factor_;

      // Merge the hosts vectors to just have hosts added.
      // Assumes that the old host_added_ is exclusive to new hosts_added_ and
      // new hosts_removed_ only refers to the old hosts_added_.
      ASSERT(priority_state.hosts_removed_.empty(),
             "Cluster Initialization Object should apply hosts "
             "removed updates to hosts_added vector!");

      // TODO(kbaichoo): replace with a more efficient algorithm. For example
      // if the EDS cluster exposed the LoadAssignment we could just merge by
      // overwriting hosts_added.
      if (!update.hosts_removed_.empty()) {
        // Remove all hosts to be removed from the old host_added.
        std::erase_if(priority_state.hosts_added_,
                      [hosts_removed = std::cref(update.hosts_removed_)](const HostSharedPtr& ptr) {
                        return std::find(hosts_removed.get().begin(), hosts_removed.get().end(),
                                         ptr) != hosts_removed.get().end();
                      });
      }

      // Add updated host_added.
      priority_state.hosts_added_.reserve(priority_state.hosts_added_.size() +
                                          update.hosts_added_.size());
      std::copy(update.hosts_added_.begin(), update.hosts_added_.end(),
                std::back_inserter(priority_state.hosts_added_));

    } else {
      // Just copy the new priority.
      per_priority_state_.emplace(update.priority_, update);
    }
  }
}

void ClusterManagerImpl::postThreadLocalHealthFailure(const HostSharedPtr& host) {
  tls_.runOnAllThreads([host](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    cluster_manager->onHostHealthFailure(host);
  });
}

void ClusterManagerImpl::postThreadLocalHttpConnPoolUsed(
    const std::string& cluster_name,
    const ThreadLocalClusterManagerImpl::HttpConnPoolParams& params) {
  tls_.runOnAllThreads(
      [cluster_name, params](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
        if (!cluster_manager.has_value() || Envoy::Thread::MainThread::isMainThread()) {
          return;
        }
        OptRef<ThreadLocalClusterManagerImpl::ClusterEntry> entry =
            cluster_manager->getClusterEntry(cluster_name);
        if (!entry.has_value()) {
          entry = makeOptRefFromPtr(cluster_manager->initializeClusterInlineIfExists(cluster_name));
        }
        if (!entry.has_value()) {
          return;
        }
        entry->onHttpConnPoolUsed(params);
      });
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::onHttpConnPoolUsed(
    const HttpConnPoolParams& params) {
  if (!maybeAddHttpConnPoolParams(params)) {
    return;
  }
  for (const auto& host_set : priority_set_.hostSetsPerPriority()) {
    for (const auto& host : host_set->hosts()) {
      scheduleBootstrapPreconnectFloor(host, params);
    }
  }
}

void ClusterManagerImpl::postThreadLocalHealthRecovery(const HostSharedPtr& host) {
  // Health recovery is only relevant for eager preconnect floor today.
  if (host->cluster().eagerPreconnectFloor() == 0) {
    return;
  }
  host->resetConsecutiveEagerPreconnectFloorFailures();
  tls_.runOnAllThreads([host](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    if (!cluster_manager.has_value() || Envoy::Thread::MainThread::isMainThread()) {
      return;
    }
    cluster_manager->onHostHealthRecovery(host);
  });
}

Host::CreateConnectionData ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::tcpConn(
    LoadBalancerContext* context) {
  HostConstSharedPtr logical_host =
      LoadBalancer::onlyAllowSynchronousHostSelection(chooseHost(context));

  if (logical_host) {
    auto conn_info = logical_host->createConnection(
        parent_.thread_local_dispatcher_, nullptr,
        context == nullptr ? nullptr : context->upstreamTransportSocketOptions());
    if ((cluster_info_->features() &
         ClusterInfo::Features::CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE) &&
        conn_info.connection_ != nullptr) {
      auto conn_map_iter = parent_.host_tcp_conn_map_.find(logical_host);
      if (conn_map_iter == parent_.host_tcp_conn_map_.end()) {
        conn_map_iter =
            parent_.host_tcp_conn_map_.try_emplace(logical_host, logical_host->acquireHandle())
                .first;
      }
      auto& conn_map = conn_map_iter->second;
      conn_map.connections_.emplace(
          conn_info.connection_.get(),
          std::make_unique<ThreadLocalClusterManagerImpl::TcpConnContainer>(
              parent_, logical_host, *conn_info.connection_));
    }
    return conn_info;
  }
  return {nullptr, nullptr};
}

Http::AsyncClient&
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::httpAsyncClient() {
  if (lazy_http_async_client_ == nullptr) {
    lazy_http_async_client_ =
        std::make_unique<Http::AsyncClientImpl>(cluster_info_, parent_.thread_local_dispatcher_,
                                                parent_.parent_.async_client_router_config_);
  }
  return *lazy_http_async_client_;
}

Tcp::AsyncTcpClientPtr
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::tcpAsyncClient(
    LoadBalancerContext* context, Tcp::AsyncTcpClientOptionsConstSharedPtr options) {
  return std::make_unique<Tcp::AsyncTcpClientImpl>(parent_.thread_local_dispatcher_, *this, context,
                                                   options->enable_half_close);
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::updateHosts(
    const std::string& name, uint32_t priority,
    PrioritySet::UpdateHostsParams&& update_hosts_params,
    LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
    const HostVector& hosts_removed, std::optional<bool> weighted_priority_health,
    std::optional<uint32_t> overprovisioning_factor,
    HostLookupMapConstSharedPtr cross_priority_host_map) {
  ENVOY_LOG(debug, "membership update for TLS cluster {} added {} removed {}", name,
            hosts_added.size(), hosts_removed.size());
  priority_set_.updateHosts(priority, std::move(update_hosts_params), std::move(locality_weights),
                            hosts_added, hosts_removed, weighted_priority_health,
                            overprovisioning_factor, std::move(cross_priority_host_map));
  // If an LB is thread aware, create a new worker local LB on membership changes.
  if (lb_factory_ != nullptr && lb_factory_->recreateOnHostChangeDeprecated()) {
    ENVOY_LOG(debug, "re-creating local LB for TLS cluster {}", name);
    // Now only out-of-tree LB implementations may return true for recreateOnHostChangeDeprecated,
    // and they should be refactored to not require LB recreation.
    ENVOY_LOG_FIRST_N(
        warn, 200,
        "Re-creating local LB for TLS cluster ({}) is deprecated and the LB should be refactored "
        "to not require this",
        name);
    lb_ = createLoadBalancer();
  }

  maybeBootstrapPreconnectFloor(hosts_added);
}

bool ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::maybeAddHttpConnPoolParams(
    const HttpConnPoolParams& params) {
  auto& http_conn_pool_params = parent_.http_conn_pool_params_[cluster_info_->name()];
  for (const auto& existing : http_conn_pool_params) {
    if (existing.priority_ == params.priority_ && existing.hash_key_ == params.hash_key_) {
      return false;
    }
  }
  http_conn_pool_params.push_back(params);
  return true;
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::maybeBootstrapPreconnectFloor(
    const HttpConnPoolParams& params) {
  if (cluster_info_->eagerPreconnectFloor() == 0) {
    return;
  }
  const std::string cluster_name(cluster_info_->name());
  parent_.thread_local_dispatcher_.post([&parent = parent_, cluster_name, params]() {
    if (parent.destroying_) {
      return;
    }
    OptRef<ClusterEntry> entry = parent.getClusterEntry(cluster_name);
    if (!entry.has_value()) {
      return;
    }
    for (const auto& host_set : entry->priority_set_.hostSetsPerPriority()) {
      for (const auto& host : host_set->hosts()) {
        entry->scheduleBootstrapPreconnectFloor(host, params);
      }
    }
  });
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::maybeBootstrapPreconnectFloor(
    const HostVector& hosts) {
  if (hosts.empty() || cluster_info_->eagerPreconnectFloor() == 0) {
    return;
  }
  const std::string cluster_name(cluster_info_->name());
  auto params_it = parent_.http_conn_pool_params_.find(cluster_name);
  if (params_it == parent_.http_conn_pool_params_.end() || params_it->second.empty()) {
    return;
  }
  parent_.thread_local_dispatcher_.post([&parent = parent_, cluster_name, hosts]() {
    if (parent.destroying_) {
      return;
    }
    OptRef<ClusterEntry> entry = parent.getClusterEntry(cluster_name);
    if (!entry.has_value()) {
      return;
    }
    auto it = parent.http_conn_pool_params_.find(cluster_name);
    if (it == parent.http_conn_pool_params_.end()) {
      return;
    }
    for (const auto& host : hosts) {
      for (const auto& params : it->second) {
        entry->scheduleBootstrapPreconnectFloor(host, params);
      }
    }
  });
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::maybeBootstrapPreconnectFloor(
    const HostConstSharedPtr& host) {
  if (host == nullptr) {
    return;
  }
  const std::string cluster_name(cluster_info_->name());
  auto params_it = parent_.http_conn_pool_params_.find(cluster_name);
  if (params_it == parent_.http_conn_pool_params_.end() || params_it->second.empty()) {
    return;
  }
  parent_.thread_local_dispatcher_.post([&parent = parent_, cluster_name, host]() {
    if (parent.destroying_) {
      return;
    }
    OptRef<ClusterEntry> entry = parent.getClusterEntry(cluster_name);
    if (!entry.has_value()) {
      return;
    }
    auto it = parent.http_conn_pool_params_.find(cluster_name);
    if (it == parent.http_conn_pool_params_.end()) {
      return;
    }
    for (const auto& params : it->second) {
      entry->maybeBootstrapPreconnectFloor(host, params);
    }
  });
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::maybeBootstrapPreconnectFloor(
    const HostConstSharedPtr& host, const HttpConnPoolParams& params) {
  if (!hostEligibleForPreconnectFloor(host)) {
    return;
  }
  auto* pool = httpConnPoolImpl(host, params);
  if (pool == nullptr || pool->hasReadyConnection()) {
    return;
  }
  if (pool->maybePreconnect(1.0f)) {
    ENVOY_LOG(debug, "preconnect: opened an HTTP connection to host {} in cluster {}",
              host->address()->asString(), cluster_info_->name());
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::
    scheduleBootstrapPreconnectFloor(const HostConstSharedPtr& host,
                                     const HttpConnPoolParams& params) {
  const auto jitter = cluster_info_->eagerPreconnectFloorJitter();
  if (jitter.count() == 0) {
    maybeBootstrapPreconnectFloor(host, params);
    return;
  }

  const uint64_t delay_ms =
      std::max<uint64_t>(1, parent_.parent_.random_.random() % jitter.count());
  auto timer_it = bootstrap_timers_.emplace(bootstrap_timers_.end());
  *timer_it = parent_.thread_local_dispatcher_.createTimer([this, host, params, timer_it]() {
    auto timer = std::move(*timer_it);
    bootstrap_timers_.erase(timer_it);
    if (!parent_.destroying_) {
      maybeBootstrapPreconnectFloor(host, params);
    }
  });
  (*timer_it)->enableTimer(std::chrono::milliseconds(delay_ms));
}

bool ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::
    hostEligibleForPreconnectFloor(const HostConstSharedPtr& host) const {
  if (cluster_info_->eagerPreconnectFloor() > 0 &&
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.eager_preconnect_floor")) {
    return false;
  }
  const HostLookupMapConstSharedPtr host_map = priority_set_.crossPriorityHostMap();
  ASSERT(host_map != nullptr && host->address() != nullptr);
  if (host_map == nullptr || host->address() == nullptr) {
    return false;
  }
  const auto& found_host = host_map->findHost(host->address()->asString());
  if (found_host.get() != host.get()) {
    return false;
  }
  if (host->coarseHealth() != Host::Health::Healthy) {
    ENVOY_LOG(trace, "eager preconnect floor: skipping unhealthy host {} in cluster {}",
              host->address()->asString(), cluster_info_->name());
    return false;
  }
  if (host->consecutiveEagerPreconnectFloorFailures() >=
      cluster_info_->eagerPreconnectFloorFailureThreshold()) {
    return false;
  }
  return true;
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::updateHosts(
    const std::vector<std::reference_wrapper<const ThreadLocalClusterUpdateParams::PerPriority>>&
        updates,
    HostLookupMapConstSharedPtr cross_priority_host_map) {
  // Nothing to apply. Return early so we match the per-priority path, which simply iterates an
  // empty update list and does nothing: no batch host update (and so no end-of-batch member update
  // callback fired with an empty diff) and no load balancer recreation.
  if (updates.empty()) {
    return;
  }

  ENVOY_LOG(debug, "batch membership update for TLS cluster {} across {} priorities",
            cluster_info_->name(), updates.size());
  BatchUpdateHelper helper(updates, std::move(cross_priority_host_map));
  priority_set_.batchHostUpdate(helper);

  // Mirror the individual updateHosts() path: if an LB is thread aware, create a new worker local
  // LB on membership changes. In the batch path we recreate it once for the whole batch rather than
  // once per priority.
  if (lb_factory_ != nullptr && lb_factory_->recreateOnHostChangeDeprecated()) {
    ENVOY_LOG(debug, "re-creating local LB for TLS cluster {}", cluster_info_->name());
    ENVOY_LOG_FIRST_N(
        warn, 200,
        "Re-creating local LB for TLS cluster ({}) is deprecated and the LB should be refactored "
        "to not require this",
        cluster_info_->name());
    lb_ = createLoadBalancer();
  }

  HostVector all_hosts_added;
  for (const auto& update : updates) {
    all_hosts_added.insert(all_hosts_added.end(), update.get().hosts_added_.begin(),
                           update.get().hosts_added_.end());
  }
  maybeBootstrapPreconnectFloor(all_hosts_added);
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::drainConnPools(
    const HostVector& hosts_removed) {
  for (const auto& host : hosts_removed) {
    parent_.drainOrCloseConnPools(host, ConnectionPool::DrainBehavior::DrainAndDelete);
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::drainConnPools() {
  for (auto& host_set : priority_set_.hostSetsPerPriority()) {
    drainConnPools(host_set->hosts());
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::drainConnPools(
    DrainConnectionsHostPredicate predicate, ConnectionPool::DrainBehavior behavior) {
  for (auto& host_set : priority_set_.hostSetsPerPriority()) {
    for (const auto& host : host_set->hosts()) {
      if (predicate != nullptr && !predicate(*host)) {
        continue;
      }

      parent_.drainOrCloseConnPools(host, behavior);
    }
  }
}

ClusterUpdateCallbacksHandlePtr
ClusterManagerImpl::addThreadLocalClusterUpdateCallbacks(ClusterUpdateCallbacks& cb) {
  ThreadLocalClusterManagerImpl& cluster_manager = *tls_;
  return cluster_manager.addClusterUpdateCallbacks(cb);
}

absl::StatusOr<OdCdsApiHandlePtr>
ClusterManagerImpl::allocateOdCdsApi(OdCdsCreationFunction creation_function,
                                     const envoy::config::core::v3::ConfigSource& odcds_config,
                                     OptRef<xds::core::v3::ResourceLocator> odcds_resources_locator,
                                     ProtobufMessage::ValidationVisitor& validation_visitor) {
  // Generate a unique key based on config and locator. This enables reuse of subscriptions
  // with the same configuration. Note that timeout is intentionally not part of the hash,
  // so different timeout values will share the same subscription.
  // Subscriptions persist for the lifetime of ClusterManagerImpl and are cleaned up when
  // it is destroyed.
  uint64_t config_hash = MessageUtil::hash(odcds_config);
  if (odcds_resources_locator.has_value()) {
    config_hash = absl::HashOf(config_hash, MessageUtil::hash(*odcds_resources_locator));
  }

  auto it = odcds_subscriptions_.find(config_hash);
  if (it != odcds_subscriptions_.end()) {
    return OdCdsApiHandleImpl::create(*this, config_hash);
  }

  auto odcds_or_error =
      creation_function(odcds_config, odcds_resources_locator, xds_manager_, *this, *this,
                        *stats_.rootScope(), validation_visitor, context_);
  RETURN_IF_NOT_OK_REF(odcds_or_error.status());
  odcds_subscriptions_.emplace(config_hash, std::move(*odcds_or_error));
  return OdCdsApiHandleImpl::create(*this, config_hash);
}

ClusterDiscoveryCallbackHandlePtr
ClusterManagerImpl::requestOnDemandClusterDiscovery(uint64_t config_source_key, std::string name,
                                                    ClusterDiscoveryCallbackPtr callback,
                                                    std::chrono::milliseconds timeout) {
  ThreadLocalClusterManagerImpl& cluster_manager = *tls_;

  auto [handle, discovery_in_progress, invoker] =
      cluster_manager.cdm_.addCallback(name, std::move(callback));
  // This check will catch requests for discoveries from this thread only. If other thread
  // requested the same discovery, we will detect it in the main thread later.
  if (discovery_in_progress) {
    ENVOY_LOG(debug,
              "cm odcds: on-demand discovery for cluster {} is already in progress, something else "
              "in thread {} has already requested it",
              name, cluster_manager.thread_local_dispatcher_.name());
    // This worker thread has already requested a discovery of a cluster with this name, so
    // nothing more left to do here.
    //
    // We can't "just" return handle here, because handle is a part of the structured binding done
    // above. So it's not really a ClusterDiscoveryCallbackHandlePtr, but more like
    // ClusterDiscoveryCallbackHandlePtr&, so named return value optimization does not apply here
    // - it needs to be moved.
    return std::move(handle);
  }
  ENVOY_LOG(
      debug,
      "cm odcds: forwarding the on-demand discovery request for cluster {} to the main thread",
      name);
  // This seems to be the first request for discovery of this cluster in this worker thread. Rest
  // of the process may only happen in the main thread.
  Event::Dispatcher& worker_dispatcher = cluster_manager.thread_local_dispatcher_;
  dispatcher_.post([this, config_source_key, timeout, name = std::move(name),
                    invoker = std::move(invoker), &worker_dispatcher] {
    OdCdsApiSharedPtr odcds = odcds_subscriptions_.at(config_source_key);

    // Check for the cluster here too. It might have been added between the time when this closure
    // was posted and when it is being executed.
    if (getThreadLocalCluster(name) != nullptr) {
      ENVOY_LOG(
          debug,
          "cm odcds: the requested cluster {} is already known, posting the callback back to {}",
          name, worker_dispatcher.name());
      worker_dispatcher.post([invoker = std::move(invoker)] {
        invoker.invokeCallback(ClusterDiscoveryStatus::Available);
      });
      return;
    }

    if (pending_cluster_creations_.contains(name)) {
      ENVOY_LOG(debug, "cm odcds: on-demand discovery for cluster {} is already in progress", name);
      // We already began the discovery process for this cluster, nothing to do. If we got here,
      // it means that it was other worker thread that requested the discovery.
      return;
    }
    if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.odcds_missing_cluster_cache") &&
        !warming_clusters_.contains(name) && odcds->isKnownMissing(name)) {
      ENVOY_LOG(debug,
                "cm odcds: the requested cluster {} is already known to be missing, posting the "
                "answer back to {}",
                name, worker_dispatcher.name());
      // The config source behind this handle has already answered that the cluster doesn't
      // exist. A cluster that is warming (delivered by another config source meanwhile) is
      // deliberately not answered from the remembered answer: the cluster lifecycle callbacks
      // resolve the request with Available once the warm-up completes.
      //
      // Nothing is left pending on the main thread, so only the requesting worker is answered;
      // any other worker that asks posts here and gets its own answer.
      odcds->recordKnownMissingAnswer();
      worker_dispatcher.post([invoker = std::move(invoker)] {
        invoker.invokeAllCallbacks(ClusterDiscoveryStatus::Missing);
      });
      return;
    }
    // Start the discovery. If the cluster gets discovered, cluster manager will warm it up and
    // invoke the cluster lifecycle callbacks, that will in turn invoke our callback.
    odcds_discovery_stats_.discovery_attempt_.inc();
    odcds->updateOnDemand(name);
    // Setup the discovery timeout timer to avoid keeping callbacks indefinitely.
    auto timer = dispatcher_.createTimer([this, name] { notifyExpiredDiscovery(name); });
    timer->enableTimer(timeout);
    // Keep odcds handle alive for the duration of the discovery process.
    pending_cluster_creations_.insert(
        {std::move(name), ClusterCreation{std::move(odcds), std::move(timer)}});
  });

  // We can't "just" return handle here, because handle is a part of the structured binding done
  // above. So it's not really a ClusterDiscoveryCallbackHandlePtr, but more like
  // ClusterDiscoveryCallbackHandlePtr&, so named return value optimization does not apply here -
  // it needs to be moved.
  return std::move(handle);
}

void ClusterManagerImpl::notifyMissingCluster(absl::string_view name) {
  ENVOY_LOG(info, "cm odcds: cluster {} not found during on-demand discovery", name);
  notifyClusterDiscoveryStatus(name, ClusterDiscoveryStatus::Missing);
}

void ClusterManagerImpl::notifyExpiredDiscovery(absl::string_view name) {
  ENVOY_LOG(info, "cm odcds: on-demand discovery for cluster {} timed out", name);
  notifyClusterDiscoveryStatus(name, ClusterDiscoveryStatus::Timeout);
}

void ClusterManagerImpl::notifyClusterDiscoveryStatus(absl::string_view name,
                                                      ClusterDiscoveryStatus status) {
  auto map_node_handle = pending_cluster_creations_.extract(name);
  if (map_node_handle.empty()) {
    // Not a cluster we are interested in. This may happen when ODCDS
    // receives some cluster name in removed resources field and
    // notifies the cluster manager about it.
    return;
  }
  switch (status) {
  case ClusterDiscoveryStatus::Available:
    break;
  case ClusterDiscoveryStatus::Missing:
    odcds_discovery_stats_.discovery_missing_.inc();
    break;
  case ClusterDiscoveryStatus::Timeout:
    odcds_discovery_stats_.discovery_timeout_.inc();
    break;
  }
  // Let all worker threads know how the discovery completed.
  tls_.runOnAllThreads(
      [name = std::string(name), status](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
        ENVOY_LOG(
            trace,
            "cm cdm: starting processing cluster name {} (status {}) from the expired timer in {}",
            name, enumToInt(status), cluster_manager->thread_local_dispatcher_.name());
        cluster_manager->cdm_.processClusterName(name, status);
      });
}

Config::EdsResourcesCacheOptRef ClusterManagerImpl::edsResourcesCache() {
  // EDS caching is only supported for ADS.
  if (xds_manager_.adsMux()) {
    return xds_manager_.adsMux()->edsResourcesCache();
  }
  return {};
}

void ClusterManagerImpl::createNetworkObserverRegistries(
    Quic::EnvoyQuicNetworkObserverRegistryFactory& factory) {
#ifdef ENVOY_ENABLE_QUIC
  tls_.runOnAllThreads([&factory](OptRef<ThreadLocalClusterManagerImpl> cluster_manager) {
    ENVOY_LOG(trace, "cm: create network observer registry in {}",
              cluster_manager->thread_local_dispatcher_.name());
    cluster_manager->createThreadLocalNetworkObserverRegistry(factory);
  });
#else
  (void)factory;
#endif
}

ClusterDiscoveryManager
ClusterManagerImpl::createAndSwapClusterDiscoveryManager(std::string thread_name) {
  ThreadLocalClusterManagerImpl& cluster_manager = *tls_;
  ClusterDiscoveryManager cdm(std::move(thread_name), cluster_manager);

  cluster_manager.cdm_.swap(cdm);

  return cdm;
}

ProtobufTypes::MessagePtr
ClusterManagerImpl::dumpClusterConfigs(const Matchers::StringMatcher& name_matcher) {
  auto config_dump = std::make_unique<envoy::admin::v3::ClustersConfigDump>();
  config_dump->set_version_info(cds_api_ != nullptr ? cds_api_->versionInfo() : "");
  for (const auto& active_cluster_pair : active_clusters_) {
    const auto& cluster = *active_cluster_pair.second;
    if (!name_matcher.match(cluster.cluster_->info()->name())) {
      continue;
    }
    if (!cluster.added_via_api_) {
      auto& static_cluster = *config_dump->mutable_static_clusters()->Add();
      *static_cluster.mutable_cluster() = cluster.clusterConfigAny();
      TimestampUtil::systemClockToTimestamp(cluster.last_updated_,
                                            *(static_cluster.mutable_last_updated()));
    } else {
      auto& dynamic_cluster = *config_dump->mutable_dynamic_active_clusters()->Add();
      dynamic_cluster.set_version_info(cluster.version_info_);
      *dynamic_cluster.mutable_cluster() = cluster.clusterConfigAny();
      TimestampUtil::systemClockToTimestamp(cluster.last_updated_,
                                            *(dynamic_cluster.mutable_last_updated()));
    }
  }

  for (const auto& warming_cluster_pair : warming_clusters_) {
    const auto& cluster = *warming_cluster_pair.second;
    if (!name_matcher.match(cluster.cluster_->info()->name())) {
      continue;
    }
    auto& dynamic_cluster = *config_dump->mutable_dynamic_warming_clusters()->Add();
    dynamic_cluster.set_version_info(cluster.version_info_);
    *dynamic_cluster.mutable_cluster() = cluster.clusterConfigAny();
    TimestampUtil::systemClockToTimestamp(cluster.last_updated_,
                                          *(dynamic_cluster.mutable_last_updated()));
  }

  return config_dump;
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::ThreadLocalClusterManagerImpl(
    ClusterManagerImpl& parent, Event::Dispatcher& dispatcher,
    const std::optional<LocalClusterParams>& local_cluster_params)
    : parent_(parent), thread_local_dispatcher_(dispatcher), cdm_(dispatcher.name(), *this),
      local_stats_(generateStats(*parent.stats_.rootScope(), dispatcher.name())) {
  // If local cluster is defined then we need to initialize it first.
  if (local_cluster_params.has_value()) {
    const auto& local_cluster_name = local_cluster_params->info_->name();
    ENVOY_LOG(debug, "adding TLS local cluster {}", local_cluster_name);
    thread_local_clusters_[local_cluster_name] = std::make_unique<ClusterEntry>(
        *this, local_cluster_params->info_, local_cluster_params->load_balancer_factory_,
        local_cluster_params->host_set_factory_);
    local_priority_set_ = &thread_local_clusters_[local_cluster_name]->prioritySet();
    local_stats_.clusters_inflated_.set(thread_local_clusters_.size());
  }
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::~ThreadLocalClusterManagerImpl() {
  // Clear out connection pools as well as the thread local cluster map so that we release all
  // cluster pointers. Currently we have to free all non-local clusters before we free
  // the local cluster. This is because non-local clusters with a zone aware load balancer have a
  // member update callback registered with the local cluster.
  ENVOY_LOG(debug, "shutting down thread local cluster manager");
  destroying_ = true;
  host_http_conn_pool_map_.clear();
  host_tcp_conn_pool_map_.clear();
  ASSERT(host_tcp_conn_map_.empty());
  for (auto& cluster : thread_local_clusters_) {
    if (&cluster.second->prioritySet() != local_priority_set_) {
      cluster.second.reset();
    }
  }
  thread_local_clusters_.clear();

  // Ensure that all pools are completely destructed.
  thread_local_dispatcher_.clearDeferredDeleteList();
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::removeTcpConn(
    const HostConstSharedPtr& host, Network::ClientConnection& connection) {
  auto host_tcp_conn_map_it = host_tcp_conn_map_.find(host);
  ASSERT(host_tcp_conn_map_it != host_tcp_conn_map_.end());
  auto& connections_map = host_tcp_conn_map_it->second.connections_;
  auto it = connections_map.find(&connection);
  ASSERT(it != connections_map.end());
  connection.dispatcher().deferredDelete(std::move(it->second));
  connections_map.erase(it);
  if (connections_map.empty()) {
    host_tcp_conn_map_.erase(host_tcp_conn_map_it);
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::removeHosts(
    const std::string& name, const HostVector& hosts_removed) {
  OptRef<ClusterEntry> cluster_entry = getClusterEntry(name);
  // The if should only be possible if deferred cluster creation is enabled.
  if (!cluster_entry.has_value()) {
    ASSERT(
        parent_.deferred_cluster_creation_,
        fmt::format("Cannot find ThreadLocalCluster {}, but deferred cluster creation is disabled.",
                    name));
    ASSERT(thread_local_deferred_clusters_.contains(name),
           "Cluster with removed host is neither deferred or inflated!");
    return;
  }
  ENVOY_LOG(debug, "removing hosts for TLS cluster {} removed {}", name, hosts_removed.size());

  // We need to go through and purge any connection pools for hosts that got deleted.
  // Even if two hosts actually point to the same address this will be safe, since if a
  // host is readded it will be a different physical HostSharedPtr.
  cluster_entry->drainConnPools(hosts_removed);
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::updateClusterMembership(
    const std::string& name, uint32_t priority, PrioritySet::UpdateHostsParams update_hosts_params,
    LocalityWeightsConstSharedPtr locality_weights, const HostVector& hosts_added,
    const HostVector& hosts_removed, bool weighted_priority_health,
    uint64_t overprovisioning_factor, HostLookupMapConstSharedPtr cross_priority_host_map) {
  OptRef<ClusterEntry> cluster_entry = getClusterEntry(name);
  ASSERT(cluster_entry.has_value());
  cluster_entry->updateHosts(name, priority, std::move(update_hosts_params),
                             std::move(locality_weights), hosts_added, hosts_removed,
                             weighted_priority_health, overprovisioning_factor,
                             std::move(cross_priority_host_map));
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::onHostHealthFailure(
    const HostSharedPtr& host) {
  if (host->cluster().features() &
      ClusterInfo::Features::CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE) {
    drainOrCloseConnPools(host, std::nullopt);

    // Close non connection pool TCP connections obtained from tcpConn()
    //
    // TODO(jono): The only remaining user of the non-pooled connections seems to be the statsd
    // TCP client. Perhaps it could be rewritten to use a connection pool, and this code deleted.
    //
    // Each connection will remove itself from the TcpConnectionsMap when it closes, via its
    // Network::ConnectionCallbacks. The last removed tcp conn will remove the TcpConnectionsMap
    // from host_tcp_conn_map_, so do not cache it between iterations.
    //
    // TODO(ggreenway) PERF: If there are a large number of connections, this could take a long
    // time and halt other useful work. Consider breaking up this work. Note that this behavior is
    // noted in the configuration documentation in cluster setting
    // "close_connections_on_host_health_failure". Update the docs if this if this changes.
    while (true) {
      const auto& it = host_tcp_conn_map_.find(host);
      if (it == host_tcp_conn_map_.end()) {
        break;
      }
      TcpConnectionsMap& container = it->second;
      container.connections_.begin()->first->close(
          Network::ConnectionCloseType::NoFlush,
          StreamInfo::LocalCloseReasons::get().NonPooledTcpConnectionHostHealthFailure);
    }
  } else {
    drainOrCloseConnPools(host, ConnectionPool::DrainBehavior::DrainExistingConnections);
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::onHostHealthRecovery(
    const HostSharedPtr& host) {
  OptRef<ClusterEntry> entry = getClusterEntry(host->cluster().name());
  if (!entry.has_value()) {
    return;
  }
  entry->maybeBootstrapPreconnectFloor(host);
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::ConnPoolsContainer*
ClusterManagerImpl::ThreadLocalClusterManagerImpl::getHttpConnPoolsContainer(
    const HostConstSharedPtr& host, bool allocate) {
  auto container_iter = host_http_conn_pool_map_.find(host);
  if (container_iter == host_http_conn_pool_map_.end()) {
    if (!allocate) {
      return nullptr;
    }
    container_iter =
        host_http_conn_pool_map_.try_emplace(host, thread_local_dispatcher_, host).first;
  }

  return &container_iter->second;
}

ClusterUpdateCallbacksHandlePtr
ClusterManagerImpl::ThreadLocalClusterManagerImpl::addClusterUpdateCallbacks(
    ClusterUpdateCallbacks& cb) {
  return std::make_unique<ClusterUpdateCallbacksHandleImpl>(cb, update_callbacks_);
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::ClusterEntry(
    ThreadLocalClusterManagerImpl& parent, ClusterInfoConstSharedPtr cluster,
    const LoadBalancerFactorySharedPtr& lb_factory, HostSetFactory host_set_factory)
    : parent_(parent), cluster_info_(cluster), lb_factory_(lb_factory),
      override_host_statuses_(HostUtility::createOverrideHostStatus(cluster_info_->lbConfig())) {
  if (host_set_factory != nullptr) {
    priority_set_.setHostSetFactory(host_set_factory);
  }
  priority_set_.getOrCreateHostSet(0);

  // TODO(mattklein123): Consider converting other LBs over to thread local. All of them could
  // benefit given the healthy panic, locality, and priority calculations that take place.
  ASSERT(lb_factory_ != nullptr);
  lb_ = createLoadBalancer();
}

LoadBalancerPtr
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::createLoadBalancer() {
  return lb_factory_->create(
      {priority_set_, parent_.local_priority_set_, &connection_state_provider_});
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::drainOrCloseConnPools(
    DrainConnectionsPoolPredicate predicate, ConnectionPool::DrainBehavior behavior) {
  std::vector<HostConstSharedPtr> hosts;
  hosts.reserve(host_http_conn_pool_map_.size());
  for (const auto& [host, container] : host_http_conn_pool_map_) {
    hosts.push_back(host);
  }

  for (const auto& host : hosts) {
    const auto container = getHttpConnPoolsContainer(host);
    if (container != nullptr) {
      container->do_not_delete_ = true;
      container->pools_->drainConnectionsIf(predicate, behavior);
      container->do_not_delete_ = false;

      if (container->pools_->empty()) {
        host_http_conn_pool_map_.erase(host);
      }
    }
  }

  // Drain any matching TCP connection pool for the host.
  std::vector<HostConstSharedPtr> tcp_hosts;
  tcp_hosts.reserve(host_tcp_conn_pool_map_.size());
  for (const auto& [host, container] : host_tcp_conn_pool_map_) {
    tcp_hosts.push_back(host);
  }

  for (const auto& host : tcp_hosts) {
    const auto container = host_tcp_conn_pool_map_.find(host);
    if (container != host_tcp_conn_pool_map_.end()) {
      // Draining pools or closing connections can cause pool deletion if it becomes
      // idle. Copy `pools_` so that we aren't iterating through a container that
      // gets mutated by callbacks deleting from it.
      std::vector<Tcp::ConnectionPool::Instance*> pools;
      for (const auto& pair : container->second.pools_) {
        pools.push_back(pair.second.get());
      }

      for (auto* pool : pools) {
        if (predicate(*pool)) {
          pool->drainConnections(behavior);
        }
      }
    }
  }
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::drainOrCloseConnPools(
    const HostSharedPtr& host, std::optional<ConnectionPool::DrainBehavior> drain_behavior) {
  // Drain or close any HTTP connection pool for the host.
  {
    const auto container = getHttpConnPoolsContainer(host);
    if (container != nullptr) {
      container->do_not_delete_ = true;
      if (drain_behavior.has_value()) {
        container->pools_->drainConnections(drain_behavior.value());
      } else {
        // TODO(wbpcode): 'CLOSE_CONNECTIONS_ON_HOST_HEALTH_FAILURE' and 'closeConnections'
        // is only supported for TCP connection pools for now. Use 'DrainExistingConnections'
        // drain here as alternative.
        container->pools_->drainConnections(
            ConnectionPool::DrainBehavior::DrainExistingConnections);
      }
      container->do_not_delete_ = false;

      if (container->pools_->empty()) {
        host_http_conn_pool_map_.erase(host);
      }
    }
  }
  // Drain or close any TCP connection pool for the host.
  {
    const auto container = host_tcp_conn_pool_map_.find(host);
    if (container != host_tcp_conn_pool_map_.end()) {
      // Draining pools or closing connections can cause pool deletion if it becomes
      // idle. Copy `pools_` so that we aren't iterating through a container that
      // gets mutated by callbacks deleting from it.
      std::vector<Tcp::ConnectionPool::Instance*> pools;
      for (const auto& pair : container->second.pools_) {
        pools.push_back(pair.second.get());
      }

      for (auto* pool : pools) {
        if (drain_behavior.has_value()) {
          pool->drainConnections(drain_behavior.value());
        } else {
          pool->closeConnections();
        }
      }
    }
  }
}

ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::~ClusterEntry() {
  // We need to drain all connection pools for the cluster being removed. Then we can remove the
  // cluster.
  //
  // TODO(mattklein123): Optimally, we would just fire member changed callbacks and remove all of
  // the hosts inside of the HostImpl destructor. That is a change with wide implications, so we
  // are going with a more targeted approach for now.
  drainConnPools();
  bootstrap_timers_.clear();
}

Http::ConnectionPool::Instance*
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::httpConnPoolImpl(
    HostConstSharedPtr host, const HttpConnPoolParams& params) {
  if (!host) {
    return nullptr;
  }
  auto upstream_protocols = host->cluster().upstreamHttpProtocol(params.downstream_protocol_);
  std::optional<envoy::config::core::v3::AlternateProtocolsCacheOptions>
      alternate_protocol_options =
          host->cluster().httpProtocolOptions().alternateProtocolsCacheOptions();

  ConnPoolsContainer& container = *parent_.getHttpConnPoolsContainer(host, true);

  // Note: to simplify this, we assume that the factory is only called in the scope of this
  // function. Otherwise, we'd need to capture a few of these variables by value.
  ConnPoolsContainer::ConnPools::PoolOptRef pool =
      container.pools_->getPool(params.priority_, params.hash_key_, [&]() {
        auto pool = parent_.parent_.factory_.allocateConnPool(
            parent_.thread_local_dispatcher_, host, params.priority_, upstream_protocols,
            alternate_protocol_options, params.upstream_options_, params.transport_socket_options_,
            parent_.parent_.time_source_, parent_.cluster_manager_state_, quic_info_,
            parent_.getNetworkObserverRegistry());

        pool->addIdleCallback(
            [&parent = parent_, host, priority = params.priority_, hash_key = params.hash_key_]() {
              parent.httpConnPoolIsIdle(host, priority, hash_key);
            });

        return pool;
      });

  if (pool.has_value()) {
    return &(pool.value().get());
  }
  return nullptr;
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::httpConnPoolIsIdle(
    HostConstSharedPtr host, ResourcePriority priority, const std::vector<uint8_t>& hash_key) {
  if (destroying_) {
    // If the Cluster is being destroyed, this pool will be cleaned up by that
    // process.
    return;
  }

  ConnPoolsContainer* container = getHttpConnPoolsContainer(host);
  if (container == nullptr) {
    // This could happen if we have cleaned out the host before iterating through every
    // connection pool. Handle it by just continuing.
    return;
  }

  ENVOY_LOG(trace, "Erasing idle pool for host {}", *host);
  container->pools_->erasePool(priority, hash_key);

  // Guard deletion of the container with `do_not_delete_` to avoid deletion while
  // iterating through the container in `container->pools_->startDrain()`. See
  // comment in `ClusterManagerImpl::ThreadLocalClusterManagerImpl::drainConnPools`.
  if (!container->do_not_delete_ && container->pools_->empty()) {
    ENVOY_LOG(trace, "Pool container empty for host {}, erasing host entry", *host);
    host_http_conn_pool_map_.erase(
        host); // NOTE: `container` is erased after this point in the lambda.
  }
}

HostSelectionResponse ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::chooseHost(
    LoadBalancerContext* context) {
  auto cross_priority_host_map = priority_set_.crossPriorityHostMap();
  auto override_result = HostUtility::selectOverrideHost(cross_priority_host_map.get(),
                                                         override_host_statuses_, context);
  if (override_result.host != nullptr) {
    return {std::move(override_result.host)};
  }

  if (!override_result.strict) {
    Upstream::HostSelectionResponse host_selection = lb_->chooseHost(context);
    if (host_selection.host || host_selection.cancelable) {
      return host_selection;
    }
    cluster_info_->trafficStats()->upstream_cx_none_healthy_.inc();
    ENVOY_LOG(debug, "no healthy host");
    return host_selection;
  }

  cluster_info_->trafficStats()->upstream_cx_none_healthy_.inc();
  ENVOY_LOG(debug, "no healthy host");
  HostSelectionResponse response{nullptr};
  // Only apply the custom failure status when the destination is missing from
  // available endpoints, not when it exists but is unhealthy.
  if (override_result.status == HostUtility::OverrideHostSelectionStatus::NotFound) {
    if (context != nullptr) {
      if (auto override_host = context->overrideHostToSelect(); override_host.has_value()) {
        response.failure_status = override_host->status_on_strict_destination_not_found;
      }
    }
  }
  return response;
}

bool ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::ConnectionStateProviderImpl::
    hasReadyConnection(const HostConstSharedPtr& host) const {
  auto* http_container = parent_.parent_.getHttpConnPoolsContainer(host);
  return http_container != nullptr && http_container->pools_->hasReadyConnection();
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::ConnectionStateProviderImpl::
    preconnect(const HostConstSharedPtr& host) {
  parent_.maybeBootstrapPreconnectFloor(host);
}

HostConstSharedPtr ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::peekAnotherHost(
    LoadBalancerContext* context) {
  auto cross_priority_host_map = priority_set_.crossPriorityHostMap();
  auto override_result = HostUtility::selectOverrideHost(cross_priority_host_map.get(),
                                                         override_host_statuses_, context);
  if (override_result.host != nullptr) {
    return std::move(override_result.host);
  }
  // TODO(wbpcode): should we do strict mode check of override host here?
  return lb_->peekAnotherHost(context);
}

Tcp::ConnectionPool::Instance*
ClusterManagerImpl::ThreadLocalClusterManagerImpl::ClusterEntry::tcpConnPoolImpl(
    HostConstSharedPtr host, ResourcePriority priority, LoadBalancerContext* context) {
  // Inherit socket options from downstream connection, if set.
  std::vector<uint8_t> hash_key = {uint8_t(priority)};

  // Use downstream connection socket options for computing connection pool hash key, if any.
  // This allows socket options to control connection pooling so that connections with
  // different options are not pooled together.
  Network::Socket::OptionsSharedPtr upstream_options(std::make_shared<Network::Socket::Options>());
  if (context) {
    if (context->downstreamConnection()) {
      addOptionsIfNotNull(upstream_options, context->downstreamConnection()->socketOptions());
    }
    addOptionsIfNotNull(upstream_options, context->upstreamSocketOptions());
  }

  for (const auto& option : *upstream_options) {
    option->hashKey(hash_key);
  }

  // If configured, use the downstream connection id in pool hash key
  if (cluster_info_->connectionPoolPerDownstreamConnection() && context &&
      context->downstreamConnection()) {
    ENVOY_LOG(trace, "honoring connection_pool_per_downstream_connection");
    context->downstreamConnection()->hashKey(hash_key);
  }

  bool have_transport_socket_options = false;
  if (context != nullptr && context->upstreamTransportSocketOptions() != nullptr) {
    have_transport_socket_options = true;
    host->transportSocketFactory().hashKey(hash_key, context->upstreamTransportSocketOptions());
  }

  auto container_iter = parent_.host_tcp_conn_pool_map_.find(host);
  if (container_iter == parent_.host_tcp_conn_pool_map_.end()) {
    container_iter = parent_.host_tcp_conn_pool_map_.try_emplace(host, host->acquireHandle()).first;
  }
  TcpConnPoolsContainer& container = container_iter->second;
  auto pool_iter = container.pools_.find(hash_key);
  if (pool_iter == container.pools_.end()) {
    bool inserted;
    std::tie(pool_iter, inserted) = container.pools_.emplace(
        hash_key,
        parent_.parent_.factory_.allocateTcpConnPool(
            parent_.thread_local_dispatcher_, host, priority,
            !upstream_options->empty() ? upstream_options : nullptr,
            have_transport_socket_options ? context->upstreamTransportSocketOptions() : nullptr,
            parent_.cluster_manager_state_, cluster_info_->tcpPoolIdleTimeout()));
    ASSERT(inserted);
    pool_iter->second->addIdleCallback(
        [&parent = parent_, host, hash_key]() { parent.tcpConnPoolIsIdle(host, hash_key); });
  }

  return pool_iter->second.get();
}

void ClusterManagerImpl::ThreadLocalClusterManagerImpl::tcpConnPoolIsIdle(
    HostConstSharedPtr host, const std::vector<uint8_t>& hash_key) {
  if (destroying_) {
    // If the Cluster is being destroyed, this pool will be cleaned up by that process.
    return;
  }

  auto it = host_tcp_conn_pool_map_.find(host);
  if (it != host_tcp_conn_pool_map_.end()) {
    TcpConnPoolsContainer& container = it->second;

    auto erase_iter = container.pools_.find(hash_key);
    if (erase_iter != container.pools_.end()) {
      ENVOY_LOG(trace, "Idle pool, erasing pool for host {}", *host);
      thread_local_dispatcher_.deferredDelete(std::move(erase_iter->second));
      container.pools_.erase(erase_iter);
    }

    if (container.pools_.empty()) {
      host_tcp_conn_pool_map_.erase(
          host); // NOTE: `container` is erased after this point in the lambda.
    }
  }
}

absl::StatusOr<ClusterManagerPtr> ProdClusterManagerFactory::clusterManagerFromProto(
    const envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
  absl::Status creation_status = absl::OkStatus();
  auto cluster_manager_impl = std::unique_ptr<ClusterManagerImpl>{
      new ClusterManagerImpl(bootstrap, *this, context_, creation_status)};
  RETURN_IF_NOT_OK(creation_status);
  return cluster_manager_impl;
}

Http::ConnectionPool::InstancePtr ProdClusterManagerFactory::allocateConnPool(
    Event::Dispatcher& dispatcher, HostConstSharedPtr host, ResourcePriority priority,
    std::vector<Http::Protocol>& protocols,
    const std::optional<envoy::config::core::v3::AlternateProtocolsCacheOptions>&
        alternate_protocol_options,
    const Network::ConnectionSocket::OptionsSharedPtr& options,
    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
    TimeSource& source, ClusterConnectivityState& state, Http::PersistentQuicInfoPtr& quic_info,
    OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry) {

  Http::HttpServerPropertiesCacheSharedPtr alternate_protocols_cache;
  if (alternate_protocol_options.has_value()) {
    // If there is configuration for an alternate protocols cache, always create one.
    alternate_protocols_cache =
        alternate_protocols_cache_manager_.getCache(alternate_protocol_options.value(), dispatcher);
  } else if (!alternate_protocol_options.has_value() &&
             (protocols.size() == 2 ||
              (protocols.size() == 1 && protocols[0] == Http::Protocol::Http2))) {
    // If there is no configuration for an alternate protocols cache, still
    // create one if there's an HTTP/2 upstream (either explicitly, or for mixed
    // HTTP/1.1 and HTTP/2 pools) to track the max concurrent streams across
    // connections.
    envoy::config::core::v3::AlternateProtocolsCacheOptions default_options;
    default_options.set_name(host->cluster().name());
    alternate_protocols_cache =
        alternate_protocols_cache_manager_.getCache(default_options, dispatcher);
  }

  std::optional<Http::HttpServerPropertiesCache::Origin> origin =
      getOrigin(transport_socket_options, host);
  if (protocols.size() == 3 &&
      context_.runtime().snapshot().featureEnabled("upstream.use_http3", 100) &&
      (!transport_socket_options || !transport_socket_options->http11ProxyInfo())) {
    ASSERT(contains(protocols,
                    {Http::Protocol::Http11, Http::Protocol::Http2, Http::Protocol::Http3}));
    ASSERT(alternate_protocol_options.has_value());
    ASSERT(alternate_protocols_cache);
#ifdef ENVOY_ENABLE_QUIC
    Envoy::Http::ConnectivityGrid::ConnectivityOptions coptions{protocols};
    if (quic_info == nullptr) {
      quic_info = Quic::createPersistentQuicInfoForCluster(dispatcher, host->cluster(), context_);
    }
    return std::make_unique<Http::ConnectivityGrid>(
        dispatcher, context_.api().randomGenerator(), host, priority, options,
        transport_socket_options, state, source, alternate_protocols_cache, coptions,
        quic_stat_names_, *stats_.rootScope(), quic_info, network_observer_registry,
        context_.overloadManager());
#else
    (void)quic_info;
    (void)network_observer_registry;
    // Should be blocked by configuration checking at an earlier point.
    PANIC("unexpected");
#endif
  }
  if (protocols.size() >= 2) {
    if (origin.has_value()) {
      envoy::config::core::v3::AlternateProtocolsCacheOptions default_options;
      default_options.set_name(host->cluster().name());
      alternate_protocols_cache =
          alternate_protocols_cache_manager_.getCache(default_options, dispatcher);
    }

    ASSERT(contains(protocols, {Http::Protocol::Http11, Http::Protocol::Http2}));
    return std::make_unique<Http::HttpConnPoolImplMixed>(
        dispatcher, context_.api().randomGenerator(), host, priority, options,
        transport_socket_options, state, origin, alternate_protocols_cache,
        context_.overloadManager());
  }
  if (protocols.size() == 1 && protocols[0] == Http::Protocol::Http2 &&
      context_.runtime().snapshot().featureEnabled("upstream.use_http2", 100)) {
    return Http::Http2::allocateConnPool(dispatcher, context_.api().randomGenerator(), host,
                                         priority, options, transport_socket_options, state,
                                         context_.overloadManager(), origin,
                                         alternate_protocols_cache);
  }
  if (protocols.size() == 1 && protocols[0] == Http::Protocol::Http3 &&
      context_.runtime().snapshot().featureEnabled("upstream.use_http3", 100)) {
#ifdef ENVOY_ENABLE_QUIC
    if (quic_info == nullptr) {
      quic_info = Quic::createPersistentQuicInfoForCluster(dispatcher, host->cluster(), context_);
    }
    return Http::Http3::allocateConnPool(
        dispatcher, context_.api().randomGenerator(), host, priority, options,
        transport_socket_options, state, quic_stat_names_, {}, *stats_.rootScope(), {}, quic_info,
        network_observer_registry, context_.overloadManager(), false);
#else
    UNREFERENCED_PARAMETER(source);
    // Should be blocked by configuration checking at an earlier point.
    PANIC("unexpected");
#endif
  }
  ASSERT(protocols.size() == 1 && protocols[0] == Http::Protocol::Http11);
  return Http::Http1::allocateConnPool(dispatcher, context_.api().randomGenerator(), host, priority,
                                       options, transport_socket_options, state,
                                       context_.overloadManager());
}

Tcp::ConnectionPool::InstancePtr ProdClusterManagerFactory::allocateTcpConnPool(
    Event::Dispatcher& dispatcher, HostConstSharedPtr host, ResourcePriority priority,
    const Network::ConnectionSocket::OptionsSharedPtr& options,
    Network::TransportSocketOptionsConstSharedPtr transport_socket_options,
    ClusterConnectivityState& state,
    std::optional<std::chrono::milliseconds> tcp_pool_idle_timeout) {
  ENVOY_LOG_MISC(debug, "Allocating TCP conn pool");
  return std::make_unique<Tcp::ConnPoolImpl>(dispatcher, host, priority, options,
                                             transport_socket_options, state, tcp_pool_idle_timeout,
                                             context_.overloadManager());
}

absl::StatusOr<std::pair<ClusterSharedPtr, ThreadAwareLoadBalancerPtr>>
ProdClusterManagerFactory::clusterFromProto(const envoy::config::cluster::v3::Cluster& cluster,
                                            Outlier::EventLoggerSharedPtr outlier_event_logger,
                                            bool added_via_api) {
  return ClusterFactoryImplBase::create(cluster, context_, dns_resolver_fn_, outlier_event_logger,
                                        added_via_api, makeOptRef(dns_resolver_cache_));
}

absl::StatusOr<CdsApiPtr>
ProdClusterManagerFactory::createCds(const envoy::config::core::v3::ConfigSource& cds_config,
                                     const xds::core::v3::ResourceLocator* cds_resources_locator,
                                     ClusterManager& cm, bool support_multi_ads_sources) {
  // TODO(htuch): Differentiate static vs. dynamic validation visitors.
  return CdsApiImpl::create(cds_config, cds_resources_locator, cm, *stats_.rootScope(),
                            context_.messageValidationContext().dynamicValidationVisitor(),
                            context_, support_multi_ads_sources);
}

} // namespace Upstream
} // namespace Envoy
