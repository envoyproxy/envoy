#include "source/common/config/xds_manager_impl.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/common/optref.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/core/v3/config_source.pb.validate.h"
#include "envoy/config/custom_config_validators.h"
#include "envoy/config/grpc_mux.h"
#include "envoy/config/subscription.h"
#include "envoy/config/subscription_factory.h"
#include "envoy/config/xds_config_tracker.h"
#include "envoy/config/xds_resources_delegate.h"
#include "envoy/grpc/async_client.h"
#include "envoy/grpc/async_client_manager.h"
#include "envoy/stats/scope.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/assert.h"
#include "source/common/common/backoff_strategy.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/config/custom_config_validators_impl.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/config/singleton_subscription_adapter.h"
#include "source/common/config/subscription_factory_impl.h"
#include "source/common/config/utility.h"
#include "source/common/config/xds_resource.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/upstream/load_stats_reporter_impl.h"

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {
namespace {
absl::Status createUniqueClients(Grpc::AsyncClientManager& async_client_manager,
                                 const envoy::config::core::v3::ApiConfigSource& config_source,
                                 Stats::Scope& stats_scope, bool skip_cluster_check,
                                 bool xdstp_config_source,
                                 Grpc::RawAsyncClientSharedPtr& primary_client,
                                 Grpc::RawAsyncClientSharedPtr& failover_client) {
  auto factory_primary_or_error = Config::Utility::factoryForGrpcApiConfigSource(
      async_client_manager, config_source, stats_scope, skip_cluster_check, 0 /*grpc_service_idx*/,
      xdstp_config_source);
  RETURN_IF_NOT_OK_REF(factory_primary_or_error.status());
  Grpc::AsyncClientFactoryPtr factory_failover = nullptr;
  if (Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_failover_support")) {
    auto factory_failover_or_error = Config::Utility::factoryForGrpcApiConfigSource(
        async_client_manager, config_source, stats_scope, skip_cluster_check,
        1 /*grpc_service_idx*/, xdstp_config_source);
    RETURN_IF_NOT_OK_REF(factory_failover_or_error.status());
    factory_failover = std::move(factory_failover_or_error.value());
  }
  absl::StatusOr<Grpc::RawAsyncClientPtr> success =
      factory_primary_or_error.value()->createUncachedRawAsyncClient();
  RETURN_IF_NOT_OK_REF(success.status());
  primary_client = std::move(*success);
  if (factory_failover) {
    success = factory_failover->createUncachedRawAsyncClient();
    RETURN_IF_NOT_OK_REF(success.status());
    failover_client = std::move(*success);
  }
  return absl::OkStatus();
}

absl::Status createSharedClients(Grpc::AsyncClientManager& async_client_manager,
                                 const envoy::config::core::v3::ApiConfigSource& api_config_source,
                                 Stats::Scope& stats_scope, bool skip_cluster_check,
                                 bool xdstp_config_source,
                                 Grpc::RawAsyncClientSharedPtr& primary_client,
                                 Grpc::RawAsyncClientSharedPtr& failover_client) {
  absl::StatusOr<Envoy::OptRef<const envoy::config::core::v3::GrpcService>> maybe_grpc_service =
      Utility::getGrpcConfigFromApiConfigSource(api_config_source, /*grpc_service_idx*/ 0,
                                                xdstp_config_source);
  RETURN_IF_NOT_OK_REF(maybe_grpc_service.status());
  if (maybe_grpc_service.value().has_value()) {
    absl::StatusOr<Grpc::RawAsyncClientSharedPtr> success =
        async_client_manager.getOrCreateRawAsyncClientWithHashKey(
            Grpc::GrpcServiceConfigWithHashKey(*maybe_grpc_service.value()), stats_scope,
            skip_cluster_check);
    RETURN_IF_NOT_OK_REF(success.status());
    primary_client = std::move(*success);
  }
  if (Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_failover_support")) {
    absl::StatusOr<Envoy::OptRef<const envoy::config::core::v3::GrpcService>> maybe_grpc_service =
        Utility::getGrpcConfigFromApiConfigSource(api_config_source, /*grpc_service_idx*/ 1,
                                                  xdstp_config_source);
    RETURN_IF_NOT_OK_REF(maybe_grpc_service.status());
    if (maybe_grpc_service.value().has_value()) {
      absl::StatusOr<Grpc::RawAsyncClientSharedPtr> success =
          async_client_manager.getOrCreateRawAsyncClientWithHashKey(
              Grpc::GrpcServiceConfigWithHashKey(*maybe_grpc_service.value()), stats_scope,
              skip_cluster_check);
      RETURN_IF_NOT_OK_REF(success.status());
      failover_client = std::move(*success);
    }
  }
  return absl::OkStatus();
}

absl::Status createGrpcClients(Grpc::AsyncClientManager& async_client_manager,
                               const envoy::config::core::v3::ApiConfigSource& api_config_source,
                               Stats::Scope& stats_scope, bool skip_cluster_check,
                               bool xdstp_config_source,
                               Grpc::RawAsyncClientSharedPtr& primary_client,
                               Grpc::RawAsyncClientSharedPtr& failover_client) {

  if (Runtime::runtimeFeatureEnabled("envoy.restart_features.use_cached_grpc_client_for_xds")) {
    RETURN_IF_NOT_OK(createSharedClients(async_client_manager, api_config_source, stats_scope,
                                         skip_cluster_check, xdstp_config_source, primary_client,
                                         failover_client));
  } else {
    RETURN_IF_NOT_OK(createUniqueClients(async_client_manager, api_config_source, stats_scope,
                                         skip_cluster_check, xdstp_config_source, primary_client,
                                         failover_client));
  }
  if (primary_client == nullptr) {
    return absl::InvalidArgumentError("gRPC client construction failed for primary cluster.");
  }
  return absl::OkStatus();
}
} // namespace

absl::Status XdsManagerImpl::initialize(const envoy::config::bootstrap::v3::Bootstrap& bootstrap,
                                        Upstream::ClusterManager* cm) {
  ASSERT(cm != nullptr);
  cm_ = cm;

  // Initialize the XdsResourceDelegate extension, if set on the bootstrap config.
  if (bootstrap.has_xds_delegate_extension()) {
    auto& factory = Config::Utility::getAndCheckFactory<XdsResourcesDelegateFactory>(
        bootstrap.xds_delegate_extension());
    xds_resources_delegate_ = factory.createXdsResourcesDelegate(
        bootstrap.xds_delegate_extension().typed_config(),
        validation_context_.dynamicValidationVisitor(), api_, main_thread_dispatcher_);
  }

  // Initialize the XdsConfigTracker extension, if set on the bootstrap config.
  if (bootstrap.has_xds_config_tracker_extension()) {
    auto& tracker_factory = Config::Utility::getAndCheckFactory<XdsConfigTrackerFactory>(
        bootstrap.xds_config_tracker_extension());
    xds_config_tracker_ = tracker_factory.createXdsConfigTracker(
        bootstrap.xds_config_tracker_extension().typed_config(),
        validation_context_.dynamicValidationVisitor(), api_, main_thread_dispatcher_);
    if (xds_config_tracker_ != nullptr) {
      xds_config_tracker_handle_ = addXdsConfigTracker(*xds_config_tracker_);
    }
  }

  OptRef<XdsResourcesDelegate> xds_resources_delegate =
      makeOptRefFromPtr<XdsResourcesDelegate>(xds_resources_delegate_.get());
  OptRef<XdsConfigTracker> xds_config_tracker{xds_config_trackers_};

  subscription_factory_ = std::make_unique<SubscriptionFactoryImpl>(
      local_info_, main_thread_dispatcher_, *cm_, validation_context_.dynamicValidationVisitor(),
      api_, server_, *this, xds_resources_delegate, xds_config_tracker);
  return absl::OkStatus();
}

absl::Status
XdsManagerImpl::initializeAdsConnections(const envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
  // Assumes that primary clusters were already initialized by the
  // cluster-manager.
  // Setup the xDS-TP based config-sources.
  // Iterate over the ConfigSources defined in the bootstrap and initialize each as an ADS source.
  for (const auto& config_source : bootstrap.config_sources()) {
    absl::StatusOr<AuthorityData> authority_or_error = createAuthority(config_source, false);
    RETURN_IF_NOT_OK(authority_or_error.status());
    authorities_.emplace_back(std::move(*authority_or_error));
  }
  // Initialize the default_config_source as an ADS source.
  if (bootstrap.has_default_config_source()) {
    absl::StatusOr<AuthorityData> authority_or_error =
        createAuthority(bootstrap.default_config_source(), true);
    RETURN_IF_NOT_OK(authority_or_error.status());
    default_authority_ = std::make_unique<AuthorityData>(std::move(*authority_or_error));
  }

  // TODO(adisuissa): the rest of this function should be refactored so the shared
  // code with "createAuthority" is only defined once.
  // Setup the ads_config mux.
  const auto& dyn_resources = bootstrap.dynamic_resources();
  // This is the only point where distinction between delta ADS and state-of-the-world ADS is made.
  // After here, we just have a GrpcMux interface held in ads_mux_, which hides
  // whether the backing implementation is delta or SotW.
  if (dyn_resources.has_ads_config()) {
    Config::CustomConfigValidatorsPtr custom_config_validators =
        std::make_unique<Config::CustomConfigValidatorsImpl>(
            validation_context_.dynamicValidationVisitor(), server_,
            dyn_resources.ads_config().config_validators());

    auto strategy_or_error = Config::Utility::prepareJitteredExponentialBackOffStrategy(
        dyn_resources.ads_config(), random_,
        Envoy::Config::SubscriptionFactory::RetryInitialDelayMs,
        Envoy::Config::SubscriptionFactory::RetryMaxDelayMs);
    RETURN_IF_NOT_OK_REF(strategy_or_error.status());
    JitteredExponentialBackOffStrategyPtr backoff_strategy = std::move(strategy_or_error.value());

    OptRef<XdsConfigTracker> xds_config_tracker{xds_config_trackers_};

    if (dyn_resources.ads_config().api_type() ==
        envoy::config::core::v3::ApiConfigSource::DELTA_GRPC) {
      absl::Status status = Config::Utility::checkTransportVersion(dyn_resources.ads_config());
      RETURN_IF_NOT_OK(status);
      std::string name;
      if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.unified_mux")) {
        name = "envoy.config_mux.delta_grpc_mux_factory";
      } else {
        name = "envoy.config_mux.new_grpc_mux_factory";
      }
      auto* factory = Config::Utility::getFactoryByName<Config::MuxFactory>(name);
      if (!factory) {
        return absl::InvalidArgumentError(fmt::format("{} not found", name));
      }
      Grpc::RawAsyncClientSharedPtr primary_client;
      Grpc::RawAsyncClientSharedPtr failover_client;
      RETURN_IF_NOT_OK(createGrpcClients(cm_->grpcAsyncClientManager(), dyn_resources.ads_config(),
                                         *stats_.rootScope(), /*skip_cluster_check*/ false,
                                         /*xdstp_config_source*/ false, primary_client,
                                         failover_client));

      std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> lrs_factory =
          [&, primary_client]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
        return std::make_unique<Upstream::LoadStatsReporterImpl>(
            local_info_, *cm_, *stats_.rootScope(), primary_client, main_thread_dispatcher_);
      };

      ads_mux_ = factory->create(std::move(primary_client), std::move(failover_client),
                                 main_thread_dispatcher_, random_, *stats_.rootScope(),
                                 dyn_resources.ads_config(), local_info_,
                                 std::move(custom_config_validators), std::move(backoff_strategy),
                                 xds_config_tracker, {}, lrs_factory);
    } else {
      absl::Status status = Config::Utility::checkTransportVersion(dyn_resources.ads_config());
      RETURN_IF_NOT_OK(status);
      std::string name;
      if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.unified_mux")) {
        name = "envoy.config_mux.sotw_grpc_mux_factory";
      } else {
        name = "envoy.config_mux.grpc_mux_factory";
      }

      auto* factory = Config::Utility::getFactoryByName<Config::MuxFactory>(name);
      if (!factory) {
        return absl::InvalidArgumentError(fmt::format("{} not found", name));
      }
      Grpc::RawAsyncClientSharedPtr primary_client;
      Grpc::RawAsyncClientSharedPtr failover_client;
      RETURN_IF_NOT_OK(createGrpcClients(cm_->grpcAsyncClientManager(), dyn_resources.ads_config(),
                                         *stats_.rootScope(), /*skip_cluster_check*/ false,
                                         /*xdstp_config_source*/ false, primary_client,
                                         failover_client));

      std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> lrs_factory =
          [&, primary_client]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
        return std::make_unique<Upstream::LoadStatsReporterImpl>(
            local_info_, *cm_, *stats_.rootScope(), primary_client, main_thread_dispatcher_);
      };

      OptRef<XdsResourcesDelegate> xds_resources_delegate =
          makeOptRefFromPtr<XdsResourcesDelegate>(xds_resources_delegate_.get());
      ads_mux_ = factory->create(std::move(primary_client), std::move(failover_client),
                                 main_thread_dispatcher_, random_, *stats_.rootScope(),
                                 dyn_resources.ads_config(), local_info_,
                                 std::move(custom_config_validators), std::move(backoff_strategy),
                                 xds_config_tracker, xds_resources_delegate, lrs_factory);
    }
  } else {
    ads_mux_ = std::make_unique<Config::NullGrpcMuxImpl>();
  }
  return absl::OkStatus();
}

void XdsManagerImpl::startXdstpAdsMuxes() {
  // Start the ADS mux objects that were defined in `config_sources`.
  for (AuthorityData& authority : authorities_) {
    authority.grpc_mux_->start();
  }
  // Start the ADS mux of the `default_config_source`, if defined.
  if (default_authority_ != nullptr) {
    default_authority_->grpc_mux_->start();
  }
}

absl::StatusOr<SubscriptionPtr> XdsManagerImpl::subscribeToSingletonResource(
    absl::string_view resource_name, OptRef<const envoy::config::core::v3::ConfigSource> config,
    absl::string_view type_url, Stats::Scope& scope, SubscriptionCallbacks& callbacks,
    OpaqueResourceDecoderSharedPtr resource_decoder, const SubscriptionOptions& options) {
  // If the resource name is not xDS-TP based, use the old subscription way.
  if (!XdsResourceIdentifier::hasXdsTpScheme(resource_name)) {
    if (!config.has_value()) {
      return absl::InvalidArgumentError(
          fmt::format("Given subscrption to resource {} must either have an xDS-TP based "
                      "resource or a config must be provided.",
                      resource_name));
    }
    return subscription_factory_->subscriptionFromConfigSource(*config, type_url, scope, callbacks,
                                                               resource_decoder, options);
  }
  absl::StatusOr<xds::core::v3::ResourceName> resource_urn_or_error =
      XdsResourceIdentifier::decodeUrn(resource_name);
  RETURN_IF_NOT_OK(resource_urn_or_error.status());
  const xds::core::v3::ResourceName resource_urn = std::move(resource_urn_or_error.value());
  // Otherwise look at whether there is a Peer-Config.
  if (config.has_value()) {
    // If the config has authorities defined, see if those authorities match the resource's
    // authority.
    bool matched_authority = false;
    if (!config->authorities().empty()) {
      for (const auto& authority : config->authorities()) {
        if (authority.name() == resource_urn.authority()) {
          matched_authority = true;
          break;
        }
      }
      if (matched_authority) {
        // TODO(adisuissa): support this use case by adding a config-source dynamically to the
        // XdsManager.
        return absl::UnimplementedError(
            "Dynamically using non-bootstrap defined xDS-TP config sources is not yet supported.");
      }
    }
  }
  AuthorityData* matched_authority = nullptr;
  // Find the right authority from the config_sources authorities by iterating over the bootstrap
  // defined authorities.
  for (auto it = authorities_.begin(); (it != authorities_.end()); ++it) {
    if (it->authority_names_.contains(resource_urn.authority())) {
      // Found the correct authority to use, subscribe using its mux.
      matched_authority = &(*it);
      break;
    }
  }
  // No valid authority found, fallback to use the default_config_source (if defined).
  if ((matched_authority == nullptr) && (default_authority_ != nullptr)) {
    matched_authority = default_authority_.get();
  }
  // If found an xdstp-based authority, use it.
  if (matched_authority != nullptr) {
    // Use the config-source from the authorities that were added in the bootstrap.
    return subscription_factory_->subscriptionOverAdsGrpcMux(
        matched_authority->grpc_mux_, matched_authority->config_, type_url, scope, callbacks,
        resource_decoder, options);
  }
  // Nothing was matched, revert to the old-way (given the config-source) if possible.
  // This will be used for backwards compatibility.
  if (config.has_value()) {
    return subscription_factory_->subscriptionFromConfigSource(*config, type_url, scope, callbacks,
                                                               resource_decoder, options);
  }
  // No actual config source was found, return an error.
  return absl::NotFoundError(
      fmt::format("No valid authority was found for the given xDS-TP resource {}.", resource_name));
}

absl::StatusOr<std::unique_ptr<SingletonSubscription>> XdsManagerImpl::subscribeToSingletonResource(
    absl::string_view resource_name, OptRef<const envoy::config::core::v3::ConfigSource> config,
    absl::string_view type_url, Stats::Scope& scope, SingletonSubscriptionCallbacks& callbacks,
    OpaqueResourceDecoderSharedPtr resource_decoder, const SubscriptionOptions& options) {
  auto adapter_or_error = SingletonSubscriptionCallbacksAdapter::create(callbacks, resource_name);
  RETURN_IF_NOT_OK_REF(adapter_or_error.status());
  auto adapter = std::move(adapter_or_error.value());
  absl::StatusOr<SubscriptionPtr> sub_or_error = subscribeToSingletonResource(
      resource_name, config, type_url, scope, *adapter, resource_decoder, options);
  if (!sub_or_error.ok()) {
    return sub_or_error.status();
  }
  return std::make_unique<SingletonSubscriptionImpl>(std::move(sub_or_error.value()), resource_name,
                                                     std::move(adapter));
}

ScopedResume XdsManagerImpl::pause(const std::vector<std::string>& type_urls) {
  // Apply the pause on all "ADS" based sources (old-ADS-mux, and
  // xdstp-config-based sources) by collecting the per-xDS-mux scopes under a
  // single scope. Using a shared_ptr here so we can pass it to the Cleanup
  // object that is created at the return statement.
  auto scoped_resume_collection = std::make_shared<std::vector<ScopedResume>>();
  if (ads_mux_ != nullptr) {
    scoped_resume_collection->emplace_back(ads_mux_->pause(type_urls));
  }
  for (auto& authority : authorities_) {
    scoped_resume_collection->emplace_back(authority.grpc_mux_->pause(type_urls));
  }
  if (default_authority_ != nullptr) {
    scoped_resume_collection->emplace_back(default_authority_->grpc_mux_->pause(type_urls));
  }
  return std::make_unique<Cleanup>([scoped_resume_collection]() {
    // Do nothing. After this function is called the scoped_resume_collection
    // will be destroyed, and all the internal cleanups will be invoked.
  });
}

absl::Status
XdsManagerImpl::setAdsConfigSource(const envoy::config::core::v3::ApiConfigSource& config_source) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  RETURN_IF_NOT_OK(validateAdsConfig(config_source));

  return replaceAdsMux(config_source);
}

absl::StatusOr<XdsManagerImpl::AuthorityData>
XdsManagerImpl::createAuthority(const envoy::config::core::v3::ConfigSource& config_source,
                                bool allow_no_authority_names) {
  // Only the config_source.api_config_source can be used for authorities at the moment.
  if (!config_source.has_api_config_source()) {
    return absl::InvalidArgumentError(
        "Only api_config_source type is currently supported for xdstp-based config sources.");
  }

  if (!allow_no_authority_names && config_source.authorities().empty()) {
    return absl::InvalidArgumentError(
        "xdstp-based non-default config source must have at least one authority.");
  }

  // Validate that the authority names in the config source don't have repeated values.
  absl::flat_hash_set<std::string> config_source_authorities;
  config_source_authorities.reserve(config_source.authorities().size());
  for (const auto& authority : config_source.authorities()) {
    const auto ret = config_source_authorities.emplace(authority.name());
    if (!ret.second) {
      return absl::InvalidArgumentError(
          fmt::format("xdstp-based config source authority {} is configured more than once in an "
                      "xdstp-based config source.",
                      authority.name()));
    }
  }

  const auto& api_config_source = config_source.api_config_source();

  if ((api_config_source.api_type() != envoy::config::core::v3::ApiConfigSource::AGGREGATED_GRPC) &&
      (api_config_source.api_type() !=
       envoy::config::core::v3::ApiConfigSource::AGGREGATED_DELTA_GRPC)) {
    return absl::InvalidArgumentError("xdstp-based config source authority only supports "
                                      "AGGREGATED_GRPC and AGGREGATED_DELTA_GRPC types.");
  }

  Config::CustomConfigValidatorsPtr custom_config_validators =
      std::make_unique<Config::CustomConfigValidatorsImpl>(
          validation_context_.dynamicValidationVisitor(), server_,
          api_config_source.config_validators());

  auto strategy_or_error = Config::Utility::prepareJitteredExponentialBackOffStrategy(
      api_config_source, random_, Envoy::Config::SubscriptionFactory::RetryInitialDelayMs,
      Envoy::Config::SubscriptionFactory::RetryMaxDelayMs);
  RETURN_IF_NOT_OK_REF(strategy_or_error.status());
  JitteredExponentialBackOffStrategyPtr backoff_strategy = std::move(strategy_or_error.value());

  OptRef<XdsConfigTracker> xds_config_tracker{xds_config_trackers_};

  GrpcMuxSharedPtr authority_mux = nullptr;
  if (api_config_source.api_type() ==
      envoy::config::core::v3::ApiConfigSource::AGGREGATED_DELTA_GRPC) {
    absl::Status status = Config::Utility::checkTransportVersion(api_config_source);
    RETURN_IF_NOT_OK(status);
    std::string name;
    if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.unified_mux")) {
      name = "envoy.config_mux.delta_grpc_mux_factory";
    } else {
      name = "envoy.config_mux.new_grpc_mux_factory";
    }
    auto* factory = Config::Utility::getFactoryByName<Config::MuxFactory>(name);
    if (!factory) {
      return absl::InvalidArgumentError(fmt::format("{} not found", name));
    }
    Grpc::RawAsyncClientSharedPtr primary_client;
    Grpc::RawAsyncClientSharedPtr failover_client;
    RETURN_IF_NOT_OK(createGrpcClients(cm_->grpcAsyncClientManager(), api_config_source,
                                       *stats_.rootScope(), /*skip_cluster_check*/ false,
                                       /*xdstp_config_source*/ true, primary_client,
                                       failover_client));
    std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> lrs_factory =
        [&, primary_client]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
      return std::make_unique<Upstream::LoadStatsReporterImpl>(
          local_info_, *cm_, *stats_.rootScope(), primary_client, main_thread_dispatcher_);
    };

    authority_mux = factory->create(
        std::move(primary_client), std::move(failover_client), main_thread_dispatcher_, random_,
        *stats_.rootScope(), api_config_source, local_info_, std::move(custom_config_validators),
        std::move(backoff_strategy), xds_config_tracker, {}, lrs_factory);
  } else {
    ASSERT(api_config_source.api_type() ==
           envoy::config::core::v3::ApiConfigSource::AGGREGATED_GRPC);
    absl::Status status = Config::Utility::checkTransportVersion(api_config_source);
    RETURN_IF_NOT_OK(status);
    std::string name;
    if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.unified_mux")) {
      name = "envoy.config_mux.sotw_grpc_mux_factory";
    } else {
      name = "envoy.config_mux.grpc_mux_factory";
    }

    auto* factory = Config::Utility::getFactoryByName<Config::MuxFactory>(name);
    if (!factory) {
      return absl::InvalidArgumentError(fmt::format("{} not found", name));
    }
    Grpc::RawAsyncClientSharedPtr primary_client;
    Grpc::RawAsyncClientSharedPtr failover_client;
    RETURN_IF_NOT_OK(createGrpcClients(cm_->grpcAsyncClientManager(), api_config_source,
                                       *stats_.rootScope(), /*skip_cluster_check*/ false,
                                       /*xdstp_config_source*/ true, primary_client,
                                       failover_client));
    OptRef<XdsResourcesDelegate> xds_resources_delegate =
        makeOptRefFromPtr<XdsResourcesDelegate>(xds_resources_delegate_.get());

    std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> lrs_factory =
        [&, primary_client]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
      return std::make_unique<Upstream::LoadStatsReporterImpl>(
          local_info_, *cm_, *stats_.rootScope(), primary_client, main_thread_dispatcher_);
    };

    authority_mux = factory->create(
        std::move(primary_client), std::move(failover_client), main_thread_dispatcher_, random_,
        *stats_.rootScope(), api_config_source, local_info_, std::move(custom_config_validators),
        std::move(backoff_strategy), xds_config_tracker, xds_resources_delegate, lrs_factory);
  }
  ASSERT(authority_mux != nullptr);

  return AuthorityData(config_source, std::move(config_source_authorities),
                       std::move(authority_mux));
}

absl::Status
XdsManagerImpl::validateAdsConfig(const envoy::config::core::v3::ApiConfigSource& config_source) {
  auto& validation_visitor = validation_context_.staticValidationVisitor();
  TRY_ASSERT_MAIN_THREAD { MessageUtil::validate(config_source, validation_visitor); }
  END_TRY
  CATCH(const EnvoyException& e, { return absl::InternalError(e.what()); });
  return absl::OkStatus();
}

absl::Status
XdsManagerImpl::replaceAdsMux(const envoy::config::core::v3::ApiConfigSource& ads_config) {
  ASSERT(cm_ != nullptr);
  // If there was no ADS defined, reject replacement.
  const auto& bootstrap = server_.bootstrap();
  if (!bootstrap.has_dynamic_resources() || !bootstrap.dynamic_resources().has_ads_config()) {
    return absl::InternalError(
        "Cannot replace an ADS config when one wasn't previously configured in the bootstrap");
  }
  const auto& bootstrap_ads_config = server_.bootstrap().dynamic_resources().ads_config();

  // There is no support for switching between different ADS types.
  if (ads_config.api_type() != bootstrap_ads_config.api_type()) {
    return absl::InternalError(fmt::format(
        "Cannot replace an ADS config with a different api_type (expected: {})",
        envoy::config::core::v3::ApiConfigSource::ApiType_Name(bootstrap_ads_config.api_type())));
  }

  // The mux reads reuse_unchanged_resources once, when it is created.
  if (ads_config.reuse_unchanged_resources() != bootstrap_ads_config.reuse_unchanged_resources()) {
    return absl::InternalError(fmt::format(
        "Cannot replace an ADS config with a different reuse_unchanged_resources (expected: {})",
        bootstrap_ads_config.reuse_unchanged_resources()));
  }

  // There is no support for using a different config validator. Note that if
  // this is mainly because the validator could be stateful and if the delta-xDS
  // protocol is used, then the new validator will not have the context of the
  // previous one.
  if (bootstrap_ads_config.config_validators_size() != ads_config.config_validators_size()) {
    return absl::InternalError(fmt::format(
        "Cannot replace config_validators in ADS config (different size) - Previous: {}, New: {}",
        bootstrap_ads_config.config_validators_size(), ads_config.config_validators_size()));
  } else if (bootstrap_ads_config.config_validators_size() > 0) {
    const bool equal_config_validators = std::equal(
        bootstrap_ads_config.config_validators().begin(),
        bootstrap_ads_config.config_validators().end(), ads_config.config_validators().begin(),
        [](const envoy::config::core::v3::TypedExtensionConfig& a,
           const envoy::config::core::v3::TypedExtensionConfig& b) {
          return Protobuf::util::MessageDifferencer::Equivalent(a, b);
        });
    if (!equal_config_validators) {
      return absl::InternalError(fmt::format("Cannot replace config_validators in ADS config "
                                             "(different contents)\nPrevious: {}\nNew: {}",
                                             bootstrap_ads_config.DebugString(),
                                             ads_config.DebugString()));
    }
  }

  ENVOY_LOG_MISC(trace, "Replacing ADS config with:\n{}", ads_config.DebugString());
  auto strategy_or_error = Config::Utility::prepareJitteredExponentialBackOffStrategy(
      ads_config, random_, Envoy::Config::SubscriptionFactory::RetryInitialDelayMs,
      Envoy::Config::SubscriptionFactory::RetryMaxDelayMs);
  RETURN_IF_NOT_OK_REF(strategy_or_error.status());
  JitteredExponentialBackOffStrategyPtr backoff_strategy = std::move(strategy_or_error.value());

  absl::Status status = Config::Utility::checkTransportVersion(ads_config);
  RETURN_IF_NOT_OK(status);

  Grpc::RawAsyncClientSharedPtr primary_client;
  Grpc::RawAsyncClientSharedPtr failover_client;
  RETURN_IF_NOT_OK(createGrpcClients(
      cm_->grpcAsyncClientManager(), ads_config, *stats_.rootScope(), /*skip_cluster_check*/ false,
      /*xdstp_config_source*/ false, primary_client, failover_client));

  // Primary client must not be null, as the primary xDS source must be a valid one.
  // The failover_client may be null (no failover defined).
  ASSERT(primary_client != nullptr);

  std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> lrs_factory =
      [&, primary_client]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
    return std::make_unique<Upstream::LoadStatsReporterImpl>(
        local_info_, *cm_, *stats_.rootScope(), primary_client, main_thread_dispatcher_);
  };

  // This will cause a disconnect from the current sources, and replacement of the clients.
  status = ads_mux_->updateMuxSource(std::move(primary_client), std::move(failover_client),
                                     *stats_.rootScope(), std::move(backoff_strategy), ads_config,
                                     lrs_factory);
  return status;
}

class XdsConfigTrackers::Registration : public Common::CallbackHandle {
public:
  Registration(const std::shared_ptr<Trackers>& trackers, XdsConfigTracker& tracker)
      : trackers_(trackers), tracker_(tracker) {
    trackers_->entries_.push_back(this);
  }
  ~Registration() override {
    ASSERT_IS_MAIN_OR_TEST_THREAD();
    auto& entries = trackers_->entries_;
    const auto it = std::find(entries.begin(), entries.end(), this);
    ASSERT(it != entries.end());
    if (trackers_->iteration_depth_ > 0) {
      *it = nullptr;
      trackers_->has_removed_entries_ = true;
    } else {
      entries.erase(it);
    }
  }

  XdsConfigTracker& tracker() const { return tracker_; }

private:
  const std::shared_ptr<Trackers> trackers_;
  XdsConfigTracker& tracker_;
};

Common::CallbackHandlePtr XdsConfigTrackers::add(XdsConfigTracker& tracker) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  return std::make_unique<Registration>(trackers_, tracker);
}

bool XdsConfigTrackers::enabled() const {
  return std::any_of(
      trackers_->entries_.begin(), trackers_->entries_.end(),
      [](const Registration* entry) { return entry != nullptr && entry->tracker().enabled(); });
}

bool XdsConfigTrackers::supportsUnchangedResources() const {
  return std::all_of(trackers_->entries_.begin(), trackers_->entries_.end(),
                     [](const Registration* entry) {
                       return entry == nullptr || !entry->tracker().enabled() ||
                              entry->tracker().supportsUnchangedResources();
                     });
}

void XdsConfigTrackers::forEach(absl::FunctionRef<void(XdsConfigTracker&)> callback) {
  auto& trackers = *trackers_;
  ++trackers.iteration_depth_;
  Cleanup cleanup([&trackers] {
    if (--trackers.iteration_depth_ == 0 && trackers.has_removed_entries_) {
      std::erase(trackers.entries_, nullptr);
      trackers.has_removed_entries_ = false;
    }
  });
  // callbacks can remove any registration or append new ones
  const size_t size_at_start = trackers.entries_.size();
  for (size_t i = 0; i < size_at_start; ++i) {
    const auto* entry = trackers.entries_[i];
    if (entry != nullptr && entry->tracker().enabled()) {
      callback(entry->tracker());
    }
  }
}

void XdsConfigTrackers::onConfigAccepted(absl::string_view type_url,
                                         const std::vector<DecodedResourcePtr>& resources) {
  forEach([&](XdsConfigTracker& tracker) { tracker.onConfigAccepted(type_url, resources); });
}

void XdsConfigTrackers::onConfigAccepted(
    absl::string_view type_url,
    absl::Span<const envoy::service::discovery::v3::Resource* const> added_resources,
    const Protobuf::RepeatedPtrField<std::string>& removed_resources) {
  forEach([&](XdsConfigTracker& tracker) {
    tracker.onConfigAccepted(type_url, added_resources, removed_resources);
  });
}

void XdsConfigTrackers::onConfigAcceptedWithResponse(
    const envoy::service::discovery::v3::DiscoveryResponse& message,
    const std::vector<DecodedResourcePtr>& resources) {
  forEach(
      [&](XdsConfigTracker& tracker) { tracker.onConfigAcceptedWithResponse(message, resources); });
}

void XdsConfigTrackers::onConfigAcceptedWithResponse(
    const envoy::service::discovery::v3::DeltaDiscoveryResponse& message,
    absl::Span<const envoy::service::discovery::v3::Resource* const> added_resources,
    const Protobuf::RepeatedPtrField<std::string>& removed_resources) {
  forEach([&](XdsConfigTracker& tracker) {
    tracker.onConfigAcceptedWithResponse(message, added_resources, removed_resources);
  });
}

void XdsConfigTrackers::onConfigRejected(
    const envoy::service::discovery::v3::DiscoveryResponse& message,
    absl::string_view error_detail) {
  forEach([&](XdsConfigTracker& tracker) { tracker.onConfigRejected(message, error_detail); });
}

void XdsConfigTrackers::onConfigRejected(
    const envoy::service::discovery::v3::DeltaDiscoveryResponse& message,
    absl::string_view error_detail) {
  forEach([&](XdsConfigTracker& tracker) { tracker.onConfigRejected(message, error_detail); });
}

void XdsConfigTrackers::onResourceUnsubscribed(absl::string_view type_url,
                                               absl::string_view resource) {
  forEach([&](XdsConfigTracker& tracker) { tracker.onResourceUnsubscribed(type_url, resource); });
}

} // namespace Config
} // namespace Envoy
