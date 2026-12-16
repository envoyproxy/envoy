#pragma once

#include <list>
#include <string>

#include "envoy/common/callback.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/rds/config_traits.h"
#include "envoy/router/rds.h"
#include "envoy/router/route_config_update_receiver.h"
#include "envoy/server/factory_context.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/logger.h"
#include "source/common/config/on_demand_request_queue.h"
#include "source/common/protobuf/utility.h"
#include "source/common/rds/route_config_update_receiver_impl.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/vhds.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Router {

// The requests waiting for an on-demand route discovery, by the resource they wait for.
using RouteConfigRequestQueue = Envoy::Config::OnDemandRequestQueue<Http::RouteConfigUpdateResult>;

class ConfigTraitsImpl : public Rds::ConfigTraits {
public:
  ConfigTraitsImpl(ProtobufMessage::ValidationVisitor& validator) : validator_(validator) {}

  Rds::ConfigConstSharedPtr createNullConfig() const override;
  Rds::ConfigConstSharedPtr createConfig(const Protobuf::Message& rc,
                                         Server::Configuration::ServerFactoryContext& context,
                                         Init::Manager&,
                                         bool validate_clusters_default) const override;

private:
  ProtobufMessage::ValidationVisitor& validator_;
};

class RouteConfigUpdateReceiverImpl : public RouteConfigUpdateReceiver,
                                      public VhdsConfigUpdateReceiver {
public:
  RouteConfigUpdateReceiverImpl(Rds::ProtoTraits& proto_traits,
                                Server::Configuration::ServerFactoryContext& factory_context,
                                const std::string& stat_prefix, bool from_rds)
      : config_traits_(factory_context.messageValidationContext().dynamicValidationVisitor()),
        base_(config_traits_, proto_traits, factory_context), factory_context_(factory_context),
        stat_prefix_(stat_prefix), from_rds_(from_rds),
        on_demand_requests_(factory_context.mainThreadDispatcher(),
                            Http::RouteConfigUpdateResult::timedOut()) {}
  ~RouteConfigUpdateReceiverImpl() override {
    base_.warmer_.setObserver({});
    base_.warmer_.abortWarming();
    vhds_subscription_.reset();
  }

  using VirtualHostMap = std::map<std::string, envoy::config::route::v3::VirtualHost>;

  bool removeVhosts(VirtualHostMap& vhosts,
                    const Protobuf::RepeatedPtrField<std::string>& removed_vhost_names);
  bool updateVhosts(VirtualHostMap& vhosts, const VirtualHostRefVector& added_vhosts);

  // Router::RouteConfigUpdateReceiver
  absl::Status onRdsUpdate(const Protobuf::Message& rc, const std::string& version_info) override;
  bool onVhdsUpdate(const VirtualHostRefVector& added_vhosts,
                    std::set<std::string>&& added_resource_ids,
                    const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                    const std::string& version_info) override;
  void onRdsFailure() override { base_.onRdsFailure(); }
  void setObserver(OptRef<Rds::RouteConfigUpdateObserver> observer) override {
    base_.warmer_.setObserver(observer);
  }
  bool configWarming() const override { return base_.warmer_.warming(); }
  uint64_t configHash() const override { return base_.configHash(); }
  const std::optional<Rds::RouteConfigProvider::ConfigInfo>& configInfo() const override {
    return base_.configInfo();
  }
  void updateOnDemand(const std::string& alias) override {
    if (vhds_subscription_ != nullptr) {
      // try_emplace keeps the answered state of an id that is requested again.
      requested_vhds_resource_ids_.try_emplace(alias, false);
      vhds_subscription_->updateOnDemand(alias);
    }
  }
  Rds::ConfigConstSharedPtr parsedConfiguration() const override {
    return base_.parsedConfiguration();
  }
  SystemTime lastUpdated() const override { return base_.lastUpdated(); }
  const std::set<std::string>& resourceIdsInLastVhdsUpdate() const override {
    return resource_ids_in_last_update_;
  }
  bool vhdsResourceIdAnswered(const std::string& resource_id) const override {
    if (configWarming()) {
      // While an update is warming, the published configuration may predate the answer for the
      // id, so return false. The caller then queues the request, and the publish of the warming
      // update resolves it.
      // TODO(wbpcode): consider tracking the ids answered by the warming update separately.
      return false;
    }
    const auto it = requested_vhds_resource_ids_.find(resource_id);
    return it != requested_vhds_resource_ids_.end() ? it->second : false;
  }
  Common::CallbackHandlePtr
  requestVirtualHostsUpdate(const std::string& for_domain,
                            Event::Dispatcher& thread_local_dispatcher,
                            std::weak_ptr<Http::RouteConfigUpdatedCallback> route_config_updated_cb,
                            std::optional<std::chrono::milliseconds> timeout) override;
  void onVhdsConfigPublished() override;

private:
  // Posts the result to the worker the request came from, if the request is still waiting.
  static void notifyCallback(Event::Dispatcher& thread_local_dispatcher,
                             std::weak_ptr<Http::RouteConfigUpdatedCallback> cb,
                             Http::RouteConfigUpdateResult result);
  bool virtualHostExists(const std::string& alias) const;

  const Protobuf::Any& latestRouteConfigurationAny() const {
    return base_.warming_state_.route_config_any_.has_value()
               ? *base_.warming_state_.route_config_any_
               : base_.route_config_any_;
  }

  absl::StatusOr<VhdsSubscriptionPtr>
  createVhdsSubscription(const envoy::config::route::v3::RouteConfiguration& route_config,
                         Init::Manager& init_manager);

  ConfigTraitsImpl config_traits_;

  Rds::RouteConfigUpdateReceiverImpl base_;
  Server::Configuration::ServerFactoryContext& factory_context_;
  // The parent prefix alone, for example 'http.<stat_prefix>.'. A VHDS subscription of a route
  // configuration delivered over RDS is nested under that route configuration's own 'rds.'
  // namespace, which `from_rds_` selects.
  const std::string stat_prefix_;
  const bool from_rds_ = false;
  // The VHDS subscription of the currently published route configuration, if it configures VHDS.
  // It is created and replaced by onRdsUpdate(), which is where the per-update init manager that
  // its initial fetch warms up with lives.
  VhdsSubscriptionPtr vhds_subscription_;
  uint64_t last_vhds_config_hash_{0ul};

  // vhosts supplied by RDS, to be merged with VHDS vhosts in onVhdsUpdate.
  std::unique_ptr<VirtualHostMap> rds_virtual_hosts_;
  // vhosts supplied by VHDS, to be merged with RDS vhosts in onRdsUpdate.
  std::unique_ptr<VirtualHostMap> vhds_virtual_hosts_;
  std::set<std::string> resource_ids_in_last_update_;
  // The resource IDs explicitly requested on demand from the current subscription, and whether
  // the server has answered each of them in a published update.
  absl::flat_hash_map<std::string, bool> requested_vhds_resource_ids_;
  // The requests waiting for an alias to be answered, by alias.
  RouteConfigRequestQueue on_demand_requests_;
  // A flag used to determine if this instance of RouteConfigUpdateReceiverImpl hasn't been
  // deallocated. Please also see a comment in requestVirtualHostsUpdate() method implementation.
  std::shared_ptr<bool> still_alive_{std::make_shared<bool>(true)};
};

} // namespace Router
} // namespace Envoy
