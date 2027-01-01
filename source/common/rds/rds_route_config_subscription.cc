#include "source/common/rds/rds_route_config_subscription.h"

#include "source/common/common/logger.h"
#include "source/common/config/well_known_names.h"
#include "source/common/rds/util.h"
#include "source/common/stats/prefix_utility.h"

#include "absl/strings/ascii.h"

namespace Envoy {
namespace Rds {

absl::StatusOr<std::unique_ptr<RdsRouteConfigSubscription>> RdsRouteConfigSubscription::create(
    RouteConfigUpdatePtr&& config_update,
    Envoy::Config::OpaqueResourceDecoderSharedPtr&& resource_decoder,
    const envoy::config::core::v3::ConfigSource& config_source,
    const std::string& route_config_name, const uint64_t manager_identifier,
    Server::Configuration::ServerFactoryContext& factory_context, const std::string& stat_prefix,
    const std::string& rds_type, RouteConfigProviderManager& route_config_provider_manager) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<RdsRouteConfigSubscription>(new RdsRouteConfigSubscription(
      std::move(config_update), std::move(resource_decoder), config_source, route_config_name,
      manager_identifier, factory_context, stat_prefix, rds_type, route_config_provider_manager,
      creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

namespace {

// Creates the '<stat_prefix><rds type>.<route config name>.' scope of a subscription, with the
// route config name carried by an explicit 'envoy.rds_route_config' tag rather than being
// recovered from the stat name by a tag extractor.
//
// `stat_prefix` is the parent prefix alone, for example 'http.<stat_prefix>.', so that
// mergeStatPrefix() can extract its tag; the type token this subscription contributes is derived
// from `rds_type` and becomes part of the subscription's own name.
Stats::ScopeSharedPtr createStatsScope(Stats::Scope& scope, absl::string_view stat_prefix,
                                       absl::string_view rds_type,
                                       absl::string_view route_config_name) {
  const std::string type_prefix = absl::StrCat(absl::AsciiStrToLower(rds_type), ".");
  const Stats::TaggedStatName prefix =
      Stats::mergeStatPrefix(scope.symbolTable(), stat_prefix, type_prefix,
                             {{Envoy::Config::TagNames::get().RDS_ROUTE_CONFIG, route_config_name}},
                             absl::StrCat(type_prefix, route_config_name, "."));
  return scope.scopeFromTaggedName(prefix.baseName(), prefix.tags(), prefix.name());
}

} // namespace

RdsRouteConfigSubscription::RdsRouteConfigSubscription(
    RouteConfigUpdatePtr&& config_update,
    Envoy::Config::OpaqueResourceDecoderSharedPtr&& resource_decoder,
    const envoy::config::core::v3::ConfigSource& config_source,
    const std::string& route_config_name, const uint64_t manager_identifier,
    Server::Configuration::ServerFactoryContext& factory_context, const std::string& stat_prefix,
    const std::string& rds_type, RouteConfigProviderManager& route_config_provider_manager,
    absl::Status& creation_status)
    : route_config_name_(route_config_name),
      scope_(createStatsScope(factory_context.scope(), stat_prefix, rds_type, route_config_name_)),
      factory_context_(factory_context),
      parent_init_target_(
          fmt::format("RdsRouteConfigSubscription {} init {}", rds_type, route_config_name_),
          [this]() { local_init_manager_.initialize(local_init_watcher_); }),
      local_init_watcher_(fmt::format("{} local-init-watcher {}", rds_type, route_config_name_),
                          [this]() { parent_init_target_.ready(); }),
      local_init_target_(fmt::format("RdsRouteConfigSubscription {} local-init-target {}", rds_type,
                                     route_config_name_),
                         [this]() { subscription_->start({route_config_name_}); }),
      local_init_manager_(fmt::format("{} local-init-manager {}", rds_type, route_config_name_)),
      stat_prefix_(stat_prefix), rds_type_(rds_type),
      stats_({ALL_RDS_STATS(POOL_COUNTER(*scope_), POOL_GAUGE(*scope_))}),
      route_config_provider_manager_(route_config_provider_manager),
      manager_identifier_(manager_identifier), config_update_info_(std::move(config_update)),
      resource_decoder_(std::move(resource_decoder)) {
  const auto resource_type = route_config_provider_manager_.protoTraits().resourceType();
  worker_config_update_tracker_ = std::make_unique<Envoy::Config::WorkerConfigUpdateTracker>(
      factory_context.singletonManager(), resource_type, route_config_name_,
      [this]() -> std::optional<Envoy::Config::WorkerConfigUpdateTracker::Resource> {
        const auto& config_info = config_update_info_->configInfo();
        if (!config_info.has_value()) {
          return std::nullopt;
        }
        return Envoy::Config::WorkerConfigUpdateTracker::Resource{config_info->config_,
                                                                  config_info->version_};
      },
      [this]() { stats_.config_reload_worker_complete_.inc(); });
  auto subscription_or_error =
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.xdstp_based_config_singleton_subscriptions")
          ? factory_context.xdsManager().subscribeToSingletonResource(
                route_config_name_, config_source, Envoy::Grpc::Common::typeUrl(resource_type),
                *scope_, *this, resource_decoder_, {})
          : factory_context.clusterManager().subscriptionFactory().subscriptionFromConfigSource(
                config_source, Envoy::Grpc::Common::typeUrl(resource_type), *scope_, *this,
                resource_decoder_, {});
  SET_AND_RETURN_IF_NOT_OK(subscription_or_error.status(), creation_status);
  subscription_ = std::move(*subscription_or_error);
  local_init_manager_.add(local_init_target_);
  // The receiver warms up the route configuration that it builds on every update and notifies this
  // subscription once it's ready to be published.
  config_update_info_->setObserver(*this);
}

RdsRouteConfigSubscription::~RdsRouteConfigSubscription() {
  // Stop reporting the route configuration before it is destroyed below.
  worker_config_update_tracker_.reset();

  // To destroy the receiver to ensure it will never callback to this observer.
  config_update_info_->setObserver({});
  config_update_info_.reset();

  // If we get destroyed during initialization, make sure we signal that we "initialized".
  local_init_target_.ready();

  // The ownership of RdsRouteConfigProviderImpl is shared among all HttpConnectionManagers that
  // hold a shared_ptr to it. The RouteConfigProviderManager holds weak_ptrs to the
  // RdsRouteConfigProviders. Therefore, the map entry for the RdsRouteConfigProvider has to get
  // cleaned by the RdsRouteConfigProvider's destructor.
  route_config_provider_manager_.eraseDynamicProvider(manager_identifier_);
}

absl::Status RdsRouteConfigSubscription::onConfigUpdate(
    const std::vector<Envoy::Config::DecodedResourceRef>& resources,
    const std::string& version_info) {
  if (resources.empty()) {
    ENVOY_LOG(debug, "Missing {} RouteConfiguration for {} in onConfigUpdate()", rds_type_,
              route_config_name_);
    stats_.update_empty_.inc();
    // Don't signal readiness if a previous update is still warming up, that update publishes and
    // signals readiness itself. An empty resource list doesn't invalidate it: it leaves the
    // currently published route configuration in place.
    if (!config_update_info_->configWarming()) {
      config_update_info_->onRdsFailure();
      local_init_target_.ready();
    }
    return absl::OkStatus();
  }
  if (resources.size() != 1) {
    const auto msg = fmt::format("Unexpected {} resource length: {}", rds_type_, resources.size());
    ENVOY_LOG(warn, "rds: route config '{}' rejected: {}", route_config_name_, msg);
    return absl::InvalidArgumentError(msg);
  }

  const auto& route_config = resources[0].get().resource();
  Protobuf::ReflectableMessage reflectable_config = createReflectableMessage(route_config);
  if (reflectable_config->GetDescriptor()->full_name() !=
      route_config_provider_manager_.protoTraits().resourceType()) {
    const auto msg = fmt::format("Unexpected {} configuration type (expecting {}): {}", rds_type_,
                                 route_config_provider_manager_.protoTraits().resourceType(),
                                 reflectable_config->GetDescriptor()->full_name());
    ENVOY_LOG(warn, "rds: route config '{}' rejected: {}", route_config_name_, msg);
    return absl::InvalidArgumentError(msg);
  }
  if (resourceName(route_config_provider_manager_.protoTraits(), route_config) !=
      route_config_name_) {
    const auto msg =
        fmt::format("Unexpected {} configuration (expecting {}): {}", rds_type_, route_config_name_,
                    resourceName(route_config_provider_manager_.protoTraits(), route_config));
    ENVOY_LOG(warn, "rds: route config '{}' rejected: {}", route_config_name_, msg);
    return absl::InvalidArgumentError(msg);
  }
  // The new route configuration is built and warmed up by the receiver, which calls back into
  // onConfigWarmed() to publish it. Note that this may happen before onRdsUpdate() returns, i.e.
  // synchronously, if there is nothing to warm up.
  RETURN_IF_NOT_OK(config_update_info_->onRdsUpdate(route_config, version_info));
  // Only an accepted update withdraws a removal: a subscription that is still held sends no new
  // request, so after a rejected one the removal still is the server's last answer.
  removed_by_server_ = false;

  // If the update was applied and there was nothing to warm up, onConfigWarmed() has already
  // signalled readiness, so this is a no-op. Otherwise signal it here, unless an update is still
  // warming up - that one publishes and signals readiness itself.
  if (!config_update_info_->configWarming()) {
    local_init_target_.ready();
  }

  return absl::OkStatus();
}

void RdsRouteConfigSubscription::onConfigWarmed() {
  // Marked as published even if the provider fails to publish it below, since config_update_info_
  // has moved on regardless and no longer holds what earlier publishes installed on the workers.
  worker_config_update_tracker_->publish();
  const auto complete = worker_config_update_tracker_->completionCallback();
  stats_.config_reload_.inc();
  stats_.config_reload_time_ms_.set(DateUtil::nowToMilliseconds(factory_context_.timeSource()));

  // None of the statuses below are propagated to the xDS layer: the route configuration is
  // published regardless, and this is not necessarily running on the xDS update call stack, so
  // there is nothing left to reject. A failure is only logged. See the comments on the hooks in
  // the header and on RouteConfigProvider::onConfigUpdate().
  if (const absl::Status status = beforeProviderUpdate(); !status.ok()) {
    ENVOY_LOG(warn, "rds: beforeProviderUpdate() failed for route config '{}': {}",
              route_config_name_, status.message());
  }

  ENVOY_LOG(debug, "rds: loading new configuration: config_name={} hash={}", route_config_name_,
            config_update_info_->configHash());

  const auto* updated_provider = route_config_provider_;
  bool provider_updated = false;
  if (route_config_provider_ != nullptr) {
    if (const absl::Status status = route_config_provider_->onConfigUpdate(); !status.ok()) {
      ENVOY_LOG(warn, "rds: onConfigUpdate() failed for route config '{}': {}", route_config_name_,
                status.message());
    } else {
      provider_updated = true;
    }
  }

  if (const absl::Status status = afterProviderUpdate(); !status.ok()) {
    ENVOY_LOG(warn, "rds: afterProviderUpdate() failed for route config '{}': {}",
              route_config_name_, status.message());
  }

  // After afterProviderUpdate(), so that the workers have also run whatever it posted to them, e.g.
  // the scoped routes that scoped RDS updates. Before signalling readiness, which may run arbitrary
  // init watchers, so that nothing here is accessed after them.
  if (provider_updated && route_config_provider_ == updated_provider &&
      route_config_provider_ != nullptr) {
    route_config_provider_->onConfigUpdateComplete(complete);
  }

  local_init_target_.ready();
}

absl::Status RdsRouteConfigSubscription::onConfigUpdate(
    const std::vector<Envoy::Config::DecodedResourceRef>& added_resources,
    const Protobuf::RepeatedPtrField<std::string>& removed_resources, const std::string&) {
  if (!removed_resources.empty()) {
    // A removal never unpublishes the configuration a provider holds: a
    // listener cannot run without a route table (see #6879). The removal is
    // remembered and reported to the owners that registered for it. An on-demand
    // scoped-RDS scope then drops the provider, to fetch the table again when
    // next needed, or keeps it if the table never arrived and missing tables are
    // cached. Owners without such a callback keep the configuration as before.
    bool removes_this = false;
    for (const std::string& name : removed_resources) {
      if (name == route_config_name_) {
        removes_this = true;
        break;
      }
    }
    if (removes_this) {
      removed_by_server_ = true;
      ENVOY_LOG(debug, "Server sent a delta {} update removing route config '{}'", rds_type_,
                route_config_name_);
      if (const absl::Status status = removal_callback_manager_.runCallbacks(); !status.ok()) {
        ENVOY_LOG(warn, "rds: removal callback failed for route config '{}': {}",
                  route_config_name_, status.message());
      }
    } else {
      ENVOY_LOG(trace,
                "Server sent a delta {} update attempting to remove a resource "
                "(name: {}). Ignoring.",
                rds_type_, removed_resources[0]);
    }
  }
  if (!added_resources.empty()) {
    return onConfigUpdate(added_resources, added_resources[0].get().version());
  }
  return absl::OkStatus();
}

void RdsRouteConfigSubscription::onConfigUpdateFailed(
    Envoy::Config::ConfigUpdateFailureReason reason, const EnvoyException*) {
  ASSERT(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure != reason);
  // Tell the receiver as well that the RDS subscription gave up to block the owning init manager
  // and the parent (e.g. listener, filter chain) from waiting for a route configuration.
  config_update_info_->onRdsFailure();
  // We need to allow server startup to continue, even if we have a bad
  // config.
  local_init_target_.ready();
}

} // namespace Rds
} // namespace Envoy
