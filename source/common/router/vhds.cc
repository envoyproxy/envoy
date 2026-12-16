#include "source/common/router/vhds.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/subscription.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/config/api_version.h"
#include "source/common/config/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/config_impl.h"
#include "source/common/stats/prefix_utility.h"

namespace Envoy {
namespace Router {

absl::StatusOr<VhdsSubscriptionPtr> VhdsSubscription::createVhdsSubscription(
    const envoy::config::route::v3::RouteConfiguration& route_config,
    Server::Configuration::ServerFactoryContext& factory_context, const std::string& stat_prefix,
    bool from_rds, VhdsConfigUpdateReceiver& receiver, Init::Manager& init_manager) {
  const auto& vhds_config_source = route_config.vhds().config_source();
  // VHDS only supports Delta xDS. This can be specified either explicitly via DELTA_GRPC
  // or implicitly by using ADS when the parent ADS stream is in Delta mode.
  const bool is_ads = vhds_config_source.config_source_specifier_case() ==
                      envoy::config::core::v3::ConfigSource::ConfigSourceSpecifierCase::kAds;
  const bool is_delta_grpc = vhds_config_source.has_api_config_source() &&
                             vhds_config_source.api_config_source().api_type() ==
                                 envoy::config::core::v3::ApiConfigSource::DELTA_GRPC;

  if (!is_ads && !is_delta_grpc) {
    return absl::InvalidArgumentError(
        "vhds: only 'DELTA_GRPC' or 'ADS' (which uses Delta xDS) is supported as a config source.");
  }

  // If using ADS, verify the parent ADS stream is in Delta mode
  if (is_ads) {
    const auto& bootstrap = factory_context.bootstrap();
    if (!bootstrap.has_dynamic_resources() || !bootstrap.dynamic_resources().has_ads_config()) {
      return absl::InvalidArgumentError(
          "vhds: ADS config source specified but no ADS configured in bootstrap.");
    }
    const auto& ads_config = bootstrap.dynamic_resources().ads_config();
    if (ads_config.api_type() != envoy::config::core::v3::ApiConfigSource::DELTA_GRPC) {
      return absl::InvalidArgumentError(
          "vhds: ADS must use DELTA_GRPC api_type when used as VHDS config source.");
    }
  }

  if (route_config.vhds().has_on_demand_config()) {
    const auto& initial_resources = route_config.vhds().on_demand_config().initial_resources();
    const bool has_wildcard =
        std::any_of(initial_resources.begin(), initial_resources.end(),
                    [](const std::string& name) { return name == Envoy::Config::Wildcard; });
    if (has_wildcard && initial_resources.size() > 1) {
      return absl::InvalidArgumentError(
          "vhds: '*' must be the only entry in on_demand_config.initial_resources.");
    }
  }

  auto status = absl::OkStatus();
  auto ret = std::unique_ptr<VhdsSubscription>(new VhdsSubscription(
      route_config, factory_context, stat_prefix, from_rds, receiver, init_manager, status));
  RETURN_IF_ERROR(status);
  return ret;
}

// Implements callbacks to handle DeltaDiscovery protocol for VirtualHostDiscoveryService
namespace {

// Creates the '<stat_prefix>[rds.]vhds.<route config name>.' scope of a VHDS subscription. There is
// no tag extractor for the VHDS route config name, so it stays part of the tag-extracted name and
// mergeStatPrefix() only adds the tag of the parent prefix.
//
// `stat_prefix` is the parent prefix alone, for example 'http.<stat_prefix>.'. A VHDS subscription
// of a route configuration delivered over RDS is nested under that route configuration's own 'rds.'
// namespace, while one of a static route configuration is not.
Stats::ScopeSharedPtr createStatsScope(Stats::Scope& scope, absl::string_view stat_prefix,
                                       bool from_rds, absl::string_view route_config_name) {
  const Stats::TaggedStatName prefix = Stats::mergeStatPrefix(
      scope.symbolTable(), stat_prefix,
      absl::StrCat(from_rds ? "rds.vhds." : "vhds.", route_config_name, "."));
  return scope.scopeFromTaggedName(prefix.baseName(), prefix.tags(), prefix.name());
}

} // namespace

VhdsSubscription::VhdsSubscription(const envoy::config::route::v3::RouteConfiguration& route_config,
                                   Server::Configuration::ServerFactoryContext& factory_context,
                                   const std::string& stat_prefix, bool from_rds,
                                   VhdsConfigUpdateReceiver& receiver, Init::Manager& init_manager,
                                   absl::Status& status)
    : receiver_(receiver), route_config_name_(route_config.name()),
      wait_for_warm_on_init_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(route_config.vhds(), wait_for_warm_on_init, true)),
      initial_resources_([&route_config]() {
        absl::flat_hash_set<std::string> resources;
        const auto& configured = route_config.vhds().on_demand_config().initial_resources();
        if (configured.size() == 1 && configured[0] == Envoy::Config::Wildcard) {
          // A lone '*' configures a wildcard subscription (empty initial set).
          return resources;
        }
        resources.reserve(configured.size());
        for (const auto& name : configured) {
          resources.emplace(domainNameToAlias(route_config.name(), name));
        }
        return resources;
      }()),
      scope_(createStatsScope(factory_context.scope(), stat_prefix, from_rds, route_config_name_)),
      stats_({ALL_VHDS_STATS(POOL_COUNTER(*scope_))}),
      init_target_(fmt::format("VhdsConfigSubscription {}", route_config_name_),
                   [this]() {
                     // Start with the configured initial resources (none by default); other
                     // virtual hosts are fetched on demand. Accept every resource under this
                     // route configuration's namespace, so that on-demand virtual hosts -- whose
                     // resource names are "<route_config_name>/<vhost>" -- are routed back to
                     // this subscription's watch without being subscribed on the wire.
                     subscription_->accept({route_config_name_ + "/*"});
                     subscription_->start(initial_resources_);
                     if (!wait_for_warm_on_init_) {
                       init_target_.ready();
                     }
                   }),
      resource_type_helper_(factory_context.messageValidationContext().dynamicValidationVisitor(),
                            "name") {
  const auto resource_name = resource_type_helper_.getResourceName();
  Envoy::Config::SubscriptionOptions options;
  absl::StatusOr<Envoy::Config::SubscriptionPtr> status_or =
      factory_context.clusterManager().subscriptionFactory().subscriptionFromConfigSource(
          route_config.vhds().config_source(), Grpc::Common::typeUrl(resource_name), *scope_, *this,
          resource_type_helper_.resourceDecoder(), options);
  SET_AND_RETURN_IF_NOT_OK(status_or.status(), status);
  subscription_ = std::move(status_or.value());
  // Registered last, so that the target's callback never runs before subscription_ is set. That
  // can't happen with the per-update init manager, which is always Uninitialized here, but this
  // keeps it true regardless of which init manager is handed in.
  init_manager.add(init_target_);
}

void VhdsSubscription::updateOnDemand(const std::string& with_route_config_name_prefix) {
  subscription_->requestOnDemandUpdate({with_route_config_name_prefix});
}

void VhdsSubscription::onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                                            const EnvoyException*) {
  ASSERT(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure != reason);
  // We need to allow server startup to continue, even if we have a bad
  // config.
  init_target_.ready();
}

absl::Status VhdsSubscription::onConfigUpdate(
    const std::vector<Envoy::Config::DecodedResourceRef>& added_resources,
    const Protobuf::RepeatedPtrField<std::string>& removed_resources,
    const std::string& version_info) {
  VhdsConfigUpdateReceiver::VirtualHostRefVector added_vhosts;
  std::set<std::string> added_resource_ids;
  for (const auto& resource : added_resources) {
    added_resource_ids.emplace(resource.get().name());
    std::copy(resource.get().aliases().begin(), resource.get().aliases().end(),
              std::inserter(added_resource_ids, added_resource_ids.end()));
    // the management server returns empty resources (they contain no virtual hosts in this case)
    // for aliases that it couldn't resolve.
    if (!resource.get().hasResource()) {
      continue;
    }
    added_vhosts.emplace_back(
        Envoy::Protobuf::DynamicCastMessage<envoy::config::route::v3::VirtualHost>(
            resource.get().resource()));
  }
  // The receiver builds the new route configuration, warms it up and publishes it to its observer.
  // This subscription doesn't publish anything itself.
  if (receiver_.onVhdsUpdate(added_vhosts, std::move(added_resource_ids), removed_resources,
                             version_info)) {
    stats_.config_reload_.inc();
    ENVOY_LOG(debug, "vhds: loading new configuration: config_name={} version={}",
              route_config_name_, version_info);
  }

  init_target_.ready();
  return absl::OkStatus();
}

} // namespace Router
} // namespace Envoy
