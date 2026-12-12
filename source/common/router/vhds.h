#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/route/v3/route_components.pb.validate.h"
#include "envoy/config/subscription.h"
#include "envoy/http/codes.h"
#include "envoy/local_info/local_info.h"
#include "envoy/router/route_config_update_receiver.h"
#include "envoy/server/filter_config.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/singleton/instance.h"
#include "envoy/stats/scope.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/logger.h"
#include "source/common/config/resource_type_helper.h"
#include "source/common/init/target_impl.h"
#include "source/common/protobuf/utility.h"

#include "absl/base/attributes.h"
#include "absl/container/node_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

#define ALL_VHDS_STATS(COUNTER)                                                                    \
  COUNTER(config_reload)                                                                           \
  COUNTER(update_empty)

struct VhdsStats {
  ALL_VHDS_STATS(GENERATE_COUNTER_STRUCT)
};

class VhdsSubscription : public Envoy::Config::SubscriptionCallbacks,
                         Logger::Loggable<Logger::Id::router> {
public:
  static absl::StatusOr<std::unique_ptr<VhdsSubscription>>
  createVhdsSubscription(const envoy::config::route::v3::RouteConfiguration& route_config,
                         Server::Configuration::ServerFactoryContext& factory_context,
                         const std::string& stat_prefix, bool from_rds,
                         VhdsConfigUpdateReceiver& receiver, Init::Manager& init_manager);

  ~VhdsSubscription() override { init_target_.ready(); }

  void updateOnDemand(const std::string& with_route_config_name_prefix);
  static std::string domainNameToAlias(absl::string_view route_config_name,
                                       absl::string_view domain) {
    return absl::StrCat(route_config_name, "/", domain);
  }
  static std::string emptySubscriptionName(absl::string_view route_config_name) {
    return route_config_name.empty() ? "-" : absl::StrCat(route_config_name, "/-");
  }
  static absl::string_view
  aliasToDomainName(absl::string_view alias ABSL_ATTRIBUTE_LIFETIME_BOUND) {
    const auto pos = alias.find_last_of('/');
    return pos == absl::string_view::npos ? alias : alias.substr(pos + 1);
  }

private:
  VhdsSubscription(const envoy::config::route::v3::RouteConfiguration& route_config,
                   Server::Configuration::ServerFactoryContext& factory_context,
                   const std::string& stat_prefix, bool from_rds,
                   VhdsConfigUpdateReceiver& receiver, Init::Manager& init_manager,
                   absl::Status& creation_status);

  // Config::SubscriptionCallbacks
  absl::Status onConfigUpdate(const std::vector<Envoy::Config::DecodedResourceRef>&,
                              const std::string&) override {
    return absl::OkStatus();
  }
  absl::Status onConfigUpdate(const std::vector<Envoy::Config::DecodedResourceRef>&,
                              const Protobuf::RepeatedPtrField<std::string>&,
                              const std::string&) override;
  void onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                            const EnvoyException* e) override;

  // The receiver that owns this subscription. It builds the new route configuration from every
  // update and publishes it to its observer once it is warmed up.
  VhdsConfigUpdateReceiver& receiver_;
  const std::string route_config_name_;
  const bool use_subscription_selectors_{false};
  const bool wait_for_warm_on_init_;
  Stats::ScopeSharedPtr scope_;
  VhdsStats stats_;
  Envoy::Config::SubscriptionPtr subscription_;
  Init::TargetImpl init_target_;
  const Envoy::Config::ResourceTypeHelper<envoy::config::route::v3::VirtualHost>
      resource_type_helper_;
};

using VhdsSubscriptionPtr = std::unique_ptr<VhdsSubscription>;

} // namespace Router
} // namespace Envoy
