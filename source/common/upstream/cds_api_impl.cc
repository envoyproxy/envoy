#include "source/common/upstream/cds_api_impl.h"

#include "source/common/common/assert.h"
#include "source/common/config/utility.h"
#include "source/common/config/xds_resource.h"
#include "source/common/grpc/common.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"

namespace Envoy {
namespace Upstream {

absl::StatusOr<CdsApiPtr> CdsApiImpl::create(
    const envoy::config::core::v3::ConfigSource& cds_config,
    const xds::core::v3::ResourceLocator* cds_resources_locator,
    const envoy::config::core::v3::ResourceCollection* cds_default_resources, ClusterManager& cm,
    Stats::Scope& scope, ProtobufMessage::ValidationVisitor& validation_visitor,
    Server::Configuration::ServerFactoryContext& factory_context, bool support_multi_ads_sources) {
  if (cds_default_resources != nullptr) {
    const absl::Status validation_status = validateDefaultResources(
        cds_config, cds_resources_locator, *cds_default_resources, factory_context);
    if (!validation_status.ok()) {
      return absl::InvalidArgumentError(
          absl::StrCat("cds: invalid cds_default_resources: ", validation_status.message()));
    }
  }
  absl::Status creation_status = absl::OkStatus();
  auto ret = CdsApiPtr{new CdsApiImpl(cds_config, cds_resources_locator, cds_default_resources, cm,
                                      scope, validation_visitor, factory_context,
                                      support_multi_ads_sources, creation_status)};
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

absl::Status CdsApiImpl::validateDefaultResources(
    const envoy::config::core::v3::ConfigSource& cds_config,
    const xds::core::v3::ResourceLocator* cds_resources_locator,
    const envoy::config::core::v3::ResourceCollection& cds_default_resources,
    Server::Configuration::ServerFactoryContext& factory_context) {
  if (cds_resources_locator != nullptr) {
    return absl::InvalidArgumentError("cds_resources_locator must not be set.");
  }
  // Currently cds_default_resources only supports Delta xDS (either DELTA_GRPC directly or ADS
  // backed by DELTA_GRPC), matching VHDS.
  const bool is_ads = cds_config.config_source_specifier_case() ==
                      envoy::config::core::v3::ConfigSource::ConfigSourceSpecifierCase::kAds;
  const bool is_delta_grpc = cds_config.has_api_config_source() &&
                             cds_config.api_config_source().api_type() ==
                                 envoy::config::core::v3::ApiConfigSource::DELTA_GRPC;
  if (!is_ads && !is_delta_grpc) {
    return absl::InvalidArgumentError(
        "only 'DELTA_GRPC' or 'ADS' (using Delta xDS) is supported as cds_config.");
  }
  if (is_ads) {
    const auto& bootstrap = factory_context.bootstrap();
    if (!bootstrap.has_dynamic_resources() || !bootstrap.dynamic_resources().has_ads_config()) {
      return absl::InvalidArgumentError(
          "ADS cds_config specified but no ads_config is configured in bootstrap.");
    }
    if (bootstrap.dynamic_resources().ads_config().api_type() !=
        envoy::config::core::v3::ApiConfigSource::DELTA_GRPC) {
      return absl::InvalidArgumentError(
          "ADS must use DELTA_GRPC api_type when cds_default_resources is set.");
    }
  }
  RETURN_IF_NOT_OK(Config::Utility::validateResourceCollection(cds_default_resources));
  for (const std::string& name : Config::Utility::resourceCollectionNames(cds_default_resources)) {
    if (Config::XdsResourceIdentifier::hasXdsTpScheme(name)) {
      return absl::InvalidArgumentError(
          fmt::format("xdstp:// resource name '{}' is not supported yet.", name));
    }
  }
  return absl::OkStatus();
}

CdsApiImpl::CdsApiImpl(const envoy::config::core::v3::ConfigSource& cds_config,
                       const xds::core::v3::ResourceLocator* cds_resources_locator,
                       const envoy::config::core::v3::ResourceCollection* cds_default_resources,
                       ClusterManager& cm, Stats::Scope& scope,
                       ProtobufMessage::ValidationVisitor& validation_visitor,
                       Server::Configuration::ServerFactoryContext& factory_context,
                       bool support_multi_ads_sources, absl::Status& creation_status)
    : helper_(cm, "cds"), resource_type_helper_(validation_visitor, "name"), cm_(cm),
      scope_(scope.createScope("cluster_manager.cds.")), factory_context_(factory_context),
      stats_({ALL_CDS_STATS(POOL_COUNTER(*scope_), POOL_GAUGE(*scope_))}),
      support_multi_ads_sources_(support_multi_ads_sources),
      default_resources_(cds_default_resources != nullptr
                             ? Config::Utility::resourceCollectionNames(*cds_default_resources)
                             : absl::flat_hash_set<std::string>{}) {
  const auto resource_name = resource_type_helper_.getResourceName();
  absl::StatusOr<Config::SubscriptionPtr> subscription_or_error;
  if (cds_resources_locator == nullptr) {
    subscription_or_error = cm_.subscriptionFactory().subscriptionFromConfigSource(
        cds_config, Grpc::Common::typeUrl(resource_name), *scope_, *this,
        resource_type_helper_.resourceDecoder(), {});
  } else {
    subscription_or_error = cm.subscriptionFactory().collectionSubscriptionFromUrl(
        *cds_resources_locator, cds_config, resource_name, *scope_, *this,
        resource_type_helper_.resourceDecoder());
  }
  SET_AND_RETURN_IF_NOT_OK(subscription_or_error.status(), creation_status);
  subscription_ = std::move(*subscription_or_error);
}

absl::Status CdsApiImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& resources,
                                        const std::string& version_info) {
  absl::flat_hash_set<std::string> next_sotw_resource_names;
  next_sotw_resource_names.reserve(resources.size());
  std::transform(resources.cbegin(), resources.cend(),
                 std::inserter(next_sotw_resource_names, next_sotw_resource_names.begin()),
                 [](const Config::DecodedResourceRef resource) { return resource.get().name(); });

  // Other sources (e.g. OD-CDS) may add clusters, so only remove the clusters received via SotW.
  if (support_multi_ads_sources_ ||
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.cds_sotw_track_resources")) {
    // Find all the clusters that are currently used, but no longer appear in
    // the next step.
    Protobuf::RepeatedPtrField<std::string> to_remove;
    for (const std::string& cluster_name : sotw_resource_names_) {
      if (!next_sotw_resource_names.contains(cluster_name)) {
        to_remove.Add(std::string(cluster_name));
      }
    }
    absl::Status status = onConfigUpdate(resources, to_remove, version_info);
    // Even if the onConfigUpdate() above returns an error, some of the clusters
    // may have been updated. Either way, we use the new update to override the
    // contents.
    // TODO(adisuissa): This will not be needed once the xDS-Cache layer is
    // introduced, as it will keep track of only the valid resources.
    sotw_resource_names_ = std::move(next_sotw_resource_names);
    return status;
  }

  // Track the names even if unused, so enabling the guard at runtime doesn't leak clusters.
  sotw_resource_names_ = std::move(next_sotw_resource_names);

  auto all_existing_clusters = cm_.clusters();
  // Exclude the clusters which CDS wants to add.
  for (const auto& resource : resources) {
    all_existing_clusters.active_clusters_.erase(resource.get().name());
    all_existing_clusters.warming_clusters_.erase(resource.get().name());
  }
  Protobuf::RepeatedPtrField<std::string> to_remove_repeated;
  for (const auto& [cluster_name, _] : all_existing_clusters.active_clusters_) {
    UNREFERENCED_PARAMETER(_);
    *to_remove_repeated.Add() = cluster_name;
  }
  for (const auto& [cluster_name, _] : all_existing_clusters.warming_clusters_) {
    UNREFERENCED_PARAMETER(_);
    // Do not add the cluster twice when the cluster is both active and warming.
    if (!all_existing_clusters.active_clusters_.contains(cluster_name)) {
      *to_remove_repeated.Add() = cluster_name;
    }
  }
  return onConfigUpdate(resources, to_remove_repeated, version_info);
}

absl::Status
CdsApiImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& added_resources,
                           const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                           const std::string& system_version_info) {
  auto [added_or_updated, exception_msgs] =
      helper_.onConfigUpdate(added_resources, removed_resources, system_version_info);
  runInitializeCallbackIfAny();
  if (!exception_msgs.empty()) {
    return absl::InvalidArgumentError(
        fmt::format("Error adding/updating cluster(s) {}", absl::StrJoin(exception_msgs, ", ")));
  }
  if (added_or_updated > 0) {
    stats_.config_reload_.inc();
    stats_.config_reload_time_ms_.set(DateUtil::nowToMilliseconds(factory_context_.timeSource()));
  }
  return absl::OkStatus();
}

void CdsApiImpl::onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                                      const EnvoyException*) {
  ASSERT(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure != reason);
  // We need to allow server startup to continue, even if we have a bad
  // config.
  runInitializeCallbackIfAny();
}

void CdsApiImpl::runInitializeCallbackIfAny() {
  if (initialize_callback_) {
    initialize_callback_();
    initialize_callback_ = nullptr;
  }
}

} // namespace Upstream
} // namespace Envoy
