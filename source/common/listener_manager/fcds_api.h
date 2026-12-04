#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/admin/v3/config_dump_shared.pb.h"
#include "envoy/common/optref.h"
#include "envoy/common/time.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/config/subscription.h"
#include "envoy/init/manager.h"
#include "envoy/network/filter.h"
#include "envoy/server/listener_manager.h"
#include "envoy/stats/scope.h"

#include "source/common/common/logger.h"
#include "source/common/config/resource_type_helper.h"
#include "source/common/init/manager_impl.h"
#include "source/common/init/target_impl.h"
#include "source/server/transport_socket_config_impl.h"

namespace Envoy {
namespace Server {

using FilterChainProto = envoy::config::listener::v3::FilterChain;

/**
 * Callbacks for FilterChain updates from FCDS.
 */
class FilterChainUpdateCallbacks {
public:
  virtual ~FilterChainUpdateCallbacks() = default;

  /**
   * Called when a filter chain is updated. Updates expect the client to start draining the replaced
   * chains. Once the filter chain is compiled to a runtime instance, it should call the
   * subscription to update it.
   */
  virtual absl::Status onFilterChainUpdated(const FilterChainProto& proto) PURE;

  /**
   * Called when a filter chain is removed. This should also signal to cleanup the subscription.
   * Updates expect the client to start draining the replaced chains.
   */
  virtual void onFilterChainRemoved(Network::DrainableFilterChainSharedPtr&& draining) PURE;
};

/**
 * Interface for FCDS (FilterChain Discovery Service) API.
 */
class FcdsApi : public Config::SubscriptionCallbacks {
public:
  virtual ~FcdsApi() = default;

  /**
   * A target to start the subscription and block on the first compiled filter chain or failure.
   */
  virtual Init::Target& initTarget() PURE;

  /**
   * Start the FCDS subscription.
   */
  virtual void start() PURE;

  /**
   * Set the filter chain after compilation and mark the target ready.
   */
  virtual void setFilterChain(Network::DrainableFilterChainSharedPtr&& filter_chain) PURE;

  /**
   * Current filter chain.
   */
  virtual const Network::DrainableFilterChainSharedPtr& filterChain() const PURE;

  /**
   * @return the last received version info from FCDS.
   */
  virtual std::string versionInfo() const PURE;
};

using FcdsApiPtr = std::unique_ptr<FcdsApi>;

/**
 * FCDS API implementation that fetches via Config::Subscription, or that a local caller updates
 * without a subscription.
 */
class FcdsApiImpl : public FcdsApi, Logger::Loggable<Logger::Id::upstream> {
public:
  // Compact config snapshot retained for /config_dump without holding a decoded proto tree.
  struct ConfigInfo {
    std::string serialized_config_;
    std::string version_info_;
    SystemTime last_updated_;
  };

  FcdsApiImpl(const envoy::config::core::v3::ConfigSource& fcds_config,
              const std::string& filter_chain_name, FilterChainUpdateCallbacks& callbacks,
              Upstream::ClusterManager& cm, Stats::Scope& scope,
              const Config::ResourceTypeHelper<FilterChainProto>& resource_type_helper,
              TimeSource& time_source, absl::Status& creation_status);
  FcdsApiImpl(const std::string& filter_chain_name, FilterChainUpdateCallbacks& callbacks,
              TimeSource& time_source);
  ~FcdsApiImpl() override;

  // FcdsApi
  void start() override;
  Init::Target& initTarget() override { return init_target_; }
  std::string versionInfo() const override { return system_version_info_; }
  void setFilterChain(Network::DrainableFilterChainSharedPtr&& filter_chain) override;
  const Network::DrainableFilterChainSharedPtr& filterChain() const override {
    return filter_chain_;
  }

  /**
   * Updates the filter chain as an FCDS update does.
   * @return false when the filter chain is unchanged, or an error when it cannot be built.
   */
  absl::StatusOr<bool> update(const FilterChainProto& filter_chain,
                              absl::string_view version_info = "");

  /**
   * Removes the filter chain as an FCDS update does.
   */
  void remove();

  /**
   * Records a failed update attempt for /config_dump diagnostics.
   */
  void recordUpdateFailure(absl::string_view details, absl::string_view version_info);

  /**
   * @return whether the filter chain comes from an FCDS subscription.
   */
  bool hasSubscription() const { return subscription_ != nullptr; }

  const std::optional<ConfigInfo>& activeConfig() const { return active_config_; }
  // @return the warming config, or nullptr when no update is warming.
  const ConfigInfo* warmingConfig() const { return warming_config_.get(); }
  const envoy::admin::v3::UpdateFailureState* errorState() const { return error_state_.get(); }

private:
  // Config::SubscriptionCallbacks
  absl::Status onConfigUpdate(const std::vector<Config::DecodedResourceRef>& resources,
                              const std::string& version_info) override;
  absl::Status onConfigUpdate(const std::vector<Config::DecodedResourceRef>& added_resources,
                              const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                              const std::string& system_version_info) override;
  void onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                            const EnvoyException* e) override;

  const std::string filter_chain_name_;
  FilterChainUpdateCallbacks& callbacks_;
  TimeSource& time_source_;
  Stats::ScopeSharedPtr scope_;
  Init::SharedTargetImpl init_target_;
  Config::SubscriptionPtr subscription_;

  std::optional<uint64_t> config_hash_;
  std::string system_version_info_;
  Network::DrainableFilterChainSharedPtr filter_chain_;
  std::optional<ConfigInfo> active_config_;
  // Warming is rare and short-lived, so it is heap allocated to keep idle filter chains small.
  std::unique_ptr<ConfigInfo> warming_config_;
  std::unique_ptr<envoy::admin::v3::UpdateFailureState> error_state_;
  bool started_ : 1 {false};
  bool recorded_update_failure_ : 1 {false};
};

class FcdsFilterChainFactoryContextImpl : public Configuration::FilterChainFactoryContext,
                                          public Network::DrainDecision {
public:
  FcdsFilterChainFactoryContextImpl(Server::Configuration::ServerFactoryContext& server_context,
                                    const FilterChainProto& filter_chain);
  void initialize(std::function<void()> completion);

  // The context of the transport socket, whose init targets, such as SDS secrets, warm the filter
  // chain.
  Configuration::TransportSocketFactoryContext& transportSocketFactoryContext() {
    return transport_socket_factory_context_;
  }

  // DrainDecision
  bool drainClose(Network::DrainDirection) const override;
  Common::CallbackHandlePtr addOnDrainCloseCb(Network::DrainDirection, DrainCloseCb) const override;

  // Configuration::FactoryContext
  Network::DrainDecision& drainDecision() override;
  Init::Manager& initManager() override;
  Stats::Scope& scope() override;
  Stats::Scope& prefixedScope() override;
  ProtobufMessage::ValidationVisitor& messageValidationVisitor() override;
  Configuration::ServerFactoryContext& serverFactoryContext() override;
  envoy::config::core::v3::TrafficDirection direction() const override;
  bool isQuic() const override;
  bool shouldBypassOverloadManager() const override;

  void startDraining() override { is_draining_.store(true); }

private:
  Server::Configuration::ServerFactoryContext& server_context_;
  Stats::ScopeSharedPtr scope_;
  Stats::ScopeSharedPtr prefixed_scope_;
  Init::ManagerImpl init_manager_;
  Configuration::TransportSocketFactoryContextImpl transport_socket_factory_context_;
  std::atomic<bool> is_draining_{false};
  std::unique_ptr<Init::WatcherImpl> init_watcher_;
};

} // namespace Server
} // namespace Envoy
