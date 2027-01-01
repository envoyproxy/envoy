#include "source/common/router/route_config_update_receiver_impl.h"

#include <optional>
#include <string>
#include <utility>

#include "envoy/config/route/v3/route.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/config/resource_name.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/config_impl.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

namespace {

// Tracks the in-flight initial wildcard VHDS subscription inside requested_vhds_resource_ids_;
// per-host on-demand aliases always have the form "<route_config_name>/<domain>".
constexpr absl::string_view WildcardResourceId = "*";

// Resets 'route_config::virtual_hosts' by merging VirtualHost contained in
// 'rds_vhosts' and 'vhds_vhosts'.
void rebuildRouteConfigVirtualHosts(
    const RouteConfigUpdateReceiverImpl::VirtualHostMap& rds_vhosts,
    const RouteConfigUpdateReceiverImpl::VirtualHostMap& vhds_vhosts,
    envoy::config::route::v3::RouteConfiguration& route_config) {
  route_config.clear_virtual_hosts();
  const bool vhds_overrides_rds = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.vhds_overrides_rds_virtual_hosts_with_same_name");
  for (const auto& vhost : rds_vhosts) {
    if (vhds_overrides_rds && vhds_vhosts.contains(vhost.first)) {
      ENVOY_LOG_MISC(debug, "VHDS virtual host '{}' overrides RDS virtual host with the same name",
                     vhost.first);
      continue;
    }
    route_config.mutable_virtual_hosts()->Add()->CheckTypeAndMergeFrom(vhost.second);
  }
  for (const auto& vhost : vhds_vhosts) {
    route_config.mutable_virtual_hosts()->Add()->CheckTypeAndMergeFrom(vhost.second);
  }
}

} // namespace

Rds::ConfigConstSharedPtr ConfigTraitsImpl::createNullConfig() const {
  return std::make_shared<NullConfigImpl>();
}

Rds::ConfigConstSharedPtr
ConfigTraitsImpl::createConfig(const Protobuf::Message& rc,
                               Server::Configuration::ServerFactoryContext& factory_context,
                               Init::Manager& init_manager, bool validate_clusters_default) const {
  ASSERT(Envoy::Protobuf::DynamicCastMessage<envoy::config::route::v3::RouteConfiguration>(&rc));
  return THROW_OR_RETURN_VALUE(
      ConfigImpl::create(static_cast<const envoy::config::route::v3::RouteConfiguration&>(rc),
                         factory_context, validator_, init_manager, validate_clusters_default),
      std::shared_ptr<ConfigImpl>);
}

absl::Status RouteConfigUpdateReceiverImpl::onRdsUpdate(const Protobuf::Message& rc,
                                                        const std::string& version_info) {
  std::optional<Rds::ChangedConfig> changed = base_.changedConfig(rc);
  if (!changed.has_value()) {
    // The route configuration is unchanged, so there is nothing to build, warm up or publish. An
    // update that is still warming up is deliberately left alone.
    return absl::OkStatus();
  }
  ASSERT(Envoy::Protobuf::DynamicCastMessage<envoy::config::route::v3::RouteConfiguration>(&rc));
  const auto& route_config = static_cast<const envoy::config::route::v3::RouteConfiguration&>(rc);
  const bool has_vhds = route_config.has_vhds();
  const bool reuse_serialized =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.rds_reuse_serialized_route_config");

  uint64_t new_vhds_config_hash = 0ul;
  std::unique_ptr<VirtualHostMap> rds_virtual_hosts;
  // Only deep-copy RouteConfiguration when VHDS virtual hosts must be merged into it (or when
  // the runtime guard is disabled).
  std::unique_ptr<envoy::config::route::v3::RouteConfiguration> copied_route_config;
  const envoy::config::route::v3::RouteConfiguration* effective_route_config = &route_config;
  if (!reuse_serialized) {
    copied_route_config =
        std::make_unique<envoy::config::route::v3::RouteConfiguration>(route_config);
    effective_route_config = copied_route_config.get();
  }
  if (has_vhds) {
    // Exclude wait_for_warm_on_init from the subscription hash: vhds_configuration_changed only
    // gates post-initialization subscription replacement, where initial warming has already
    // completed.
    envoy::config::route::v3::Vhds vhds_for_hash = route_config.vhds();
    vhds_for_hash.clear_wait_for_warm_on_init();
    new_vhds_config_hash = MessageUtil::hash(vhds_for_hash);

    // When using VHDS, stash away RDS vhosts, so that they can be merged with VHDS vhosts in
    // onVhdsUpdate.
    rds_virtual_hosts = std::make_unique<VirtualHostMap>();
    for (const auto& vhost : route_config.virtual_hosts()) {
      rds_virtual_hosts->emplace(vhost.name(), vhost);
    }
    if (vhds_virtual_hosts_ != nullptr && !vhds_virtual_hosts_->empty()) {
      // If there are vhosts supplied by VHDS, merge them with RDS vhosts.
      if (copied_route_config == nullptr) {
        copied_route_config =
            std::make_unique<envoy::config::route::v3::RouteConfiguration>(route_config);
        effective_route_config = copied_route_config.get();
      }
      rebuildRouteConfigVirtualHosts(*rds_virtual_hosts, *vhds_virtual_hosts_,
                                     *copied_route_config);
    }
  }

  std::string update_id = fmt::format("rds {}:{}", effective_route_config->name(), version_info);
  // The init manager is kept local until the new route configuration is known to be built without
  // throwing, so that a rejected update leaves a previous update that is still warming up alone.
  auto update_init_manager = base_.warmer_.createInitManager(update_id);
  auto config =
      config_traits_.createConfig(*effective_route_config, factory_context_, *update_init_manager,
                                  false /* not validate unknown cluster */);

  // No exception, the route configuration is valid, now we can try to create VHDS if necessary.
  const bool vhds_configuration_changed = new_vhds_config_hash != last_vhds_config_hash_;

  std::unique_ptr<Init::Manager> vhds_noop_init_manager;
  std::unique_ptr<Init::Watcher> vhds_noop_init_watcher;
  VhdsSubscriptionPtr new_vhds_subscription;
  if (has_vhds) {
    if (!base_.initialized_) {
      // We are still waiting for the first valid route configuration update but received a
      // different RDS update again. Then always create a new subscription because the previous init
      // manager will be dropped and we need add the VHDS subscription to the new init manager.
      auto subscription_or_error =
          createVhdsSubscription(*effective_route_config, *update_init_manager);
      RETURN_IF_NOT_OK_REF(subscription_or_error.status());
      new_vhds_subscription = std::move(subscription_or_error.value());
    } else if (vhds_configuration_changed || vhds_subscription_ == nullptr) {
      // We have received the first valid route configuration update and the VHDS configuration has
      // changed. Then create a new subscription but use a noop init manager for this subscription
      // to avoid blocking the main init manager.
      // This is for backward compatibility: the previous implementation didn't block the new RDS
      // update if the updated VHDS subscription was not ready.
      vhds_noop_init_manager = std::make_unique<Init::ManagerImpl>(
          fmt::format("VHDS noop init manager for {}", effective_route_config->name()));
      vhds_noop_init_watcher = std::make_unique<Init::WatcherImpl>(
          fmt::format("VHDS noop init watcher for {}", effective_route_config->name()), []() {});
      auto subscription_or_error =
          createVhdsSubscription(*effective_route_config, *vhds_noop_init_manager);
      RETURN_IF_NOT_OK_REF(subscription_or_error.status());
      new_vhds_subscription = std::move(subscription_or_error.value());
    }
    // Otherwise the VHDS configuration is unchanged and its subscription is still around, so that
    // subscription is kept: it is the one that is delivering the virtual hosts of the route
    // configuration that is being updated here.
  }

  // The new route configuration and VHDS subscription have been built without error, now we can
  // update the state and start warming up.
  Protobuf::Any route_config_any;
  if (copied_route_config == nullptr) {
    MessageUtil::packFromSerialized(route_config_any, *effective_route_config,
                                    std::move(changed->serialized));
  } else {
    MessageUtil::packFrom(route_config_any, *effective_route_config);
  }
  base_.updateState(std::move(route_config_any), effective_route_config->name(), changed->hashes,
                    version_info, std::move(config), std::move(update_init_manager),
                    std::move(update_id));

  // Now, the state is updated and previous warming update is aborted (if any), we can update the
  // VHDS subscription here. So the destruction of the previous subscription will not bring any
  // side effect.
  // TODO(wbpcode): all previously requested on-demand VHDS resource IDs are lost when the
  // subscription is replaced and won't be replayed on the new subscription, so still-queued
  // requests remain queued until they time out. This is a known limitation that has existed
  // since the initial implementation of on-demand VHDS requests; it could be addressed in the
  // future if necessary.
  if (new_vhds_subscription != nullptr) {
    vhds_subscription_ = std::move(new_vhds_subscription);
    // The new subscription holds none of the aliases the old one requested, so nothing
    // guarantees pushes for them any more.
    requested_vhds_resource_ids_.clear();
    resource_ids_in_last_update_.clear();
    if (!PROTOBUF_GET_WRAPPED_OR_DEFAULT(effective_route_config->vhds(), wait_for_warm_on_init,
                                         true)) {
      requested_vhds_resource_ids_.emplace(WildcardResourceId, false);
    }
  } else if (!has_vhds) {
    // This route configuration doesn't use VHDS, so the subscription of a previous one goes away.
    vhds_subscription_.reset();
    requested_vhds_resource_ids_.clear();
    resource_ids_in_last_update_.clear();
  }
  last_vhds_config_hash_ = new_vhds_config_hash;
  rds_virtual_hosts_ = std::move(rds_virtual_hosts);

  base_.startWarming();

  if (vhds_noop_init_manager != nullptr) {
    vhds_noop_init_manager->initialize(*vhds_noop_init_watcher);
  }

  return absl::OkStatus();
}

bool RouteConfigUpdateReceiverImpl::onVhdsUpdate(
    const VirtualHostRefVector& added_vhosts, std::set<std::string>&& added_resource_ids,
    const Protobuf::RepeatedPtrField<std::string>& removed_resources,
    const std::string& version_info) {
  std::unique_ptr<VirtualHostMap> vhosts_after_this_update;
  if (vhds_virtual_hosts_ != nullptr) {
    vhosts_after_this_update = std::make_unique<VirtualHostMap>(*vhds_virtual_hosts_);
  } else {
    vhosts_after_this_update = std::make_unique<VirtualHostMap>();
  }
  if (rds_virtual_hosts_ == nullptr) {
    rds_virtual_hosts_ = std::make_unique<VirtualHostMap>();
  }
  const bool removed = removeVhosts(*vhosts_after_this_update, removed_resources);
  const bool updated = updateVhosts(*vhosts_after_this_update, added_vhosts);

  const bool vhosts_changed = removed || updated || !added_resource_ids.empty();
  if (!vhosts_changed) {
    // Nothing to rebuild, so the currently published route configuration stays in place. An update
    // that is still warming up is deliberately left alone. This update still carried no resource
    // ids, so record that, otherwise the ids of the previous update would be resolved against a
    // later publish.
    resource_ids_in_last_update_ = std::move(added_resource_ids);
    if (auto it = requested_vhds_resource_ids_.find(WildcardResourceId);
        it != requested_vhds_resource_ids_.end() && !it->second) {
      if (!configWarming()) {
        it->second = true;
        onVhdsConfigPublished();
      } else {
        resource_ids_in_last_update_.emplace(std::string(WildcardResourceId));
      }
    }
    return false;
  }

  auto route_config_after_this_update =
      std::make_unique<envoy::config::route::v3::RouteConfiguration>();
  // Merge the latest RouteConfiguration with the updated VHDS. That is the one an update that is
  // still warming up built, if any, so that this update supersedes it instead of losing it.
  const Protobuf::Any& latest_route_config_any = latestRouteConfigurationAny();
  RELEASE_ASSERT(
      MessageUtil::unpackTo(latest_route_config_any, *route_config_after_this_update).ok(),
      "Failed to unpack RouteConfiguration from Any");
  rebuildRouteConfigVirtualHosts(*rds_virtual_hosts_, *vhosts_after_this_update,
                                 *route_config_after_this_update);

  base_.updateConfig(*route_config_after_this_update, std::nullopt, version_info);
  // No exception, the new route configuration is valid, can update the state. This has to happen
  // before the update is published, because publishing runs the on-demand VHDS callbacks against
  // resourceIdsInLastVhdsUpdate().
  vhds_virtual_hosts_ = std::move(vhosts_after_this_update);
  // Only ids that were explicitly requested on demand enter the answered cache. The server may
  // name a resource or attach aliases Envoy never asked for; Envoy holds no subscription
  // interest in those, so nothing guarantees pushes for them after a stream reconnect, and
  // answering them locally later would serve permanently stale data without ever subscribing.
  // TODO(wbpcode): also take the removed_resources into account for marking requested VHDS resource
  // IDs as answered.
  for (absl::string_view resource_id : added_resource_ids) {
    if (auto it = requested_vhds_resource_ids_.find(resource_id);
        it != requested_vhds_resource_ids_.end()) {
      it->second = true;
    }
  }
  if (auto it = requested_vhds_resource_ids_.find(WildcardResourceId);
      it != requested_vhds_resource_ids_.end() && !it->second) {
    added_resource_ids.emplace(std::string(WildcardResourceId));
  }
  resource_ids_in_last_update_ = std::move(added_resource_ids);
  base_.startWarming();
  return true;
}

bool RouteConfigUpdateReceiverImpl::removeVhosts(
    VirtualHostMap& vhosts, const Protobuf::RepeatedPtrField<std::string>& removed_vhost_names) {
  bool vhosts_removed = false;
  for (const auto& vhost_name : removed_vhost_names) {
    auto found = vhosts.find(vhost_name);
    if (found != vhosts.end()) {
      vhosts_removed = true;
      vhosts.erase(vhost_name);
    }
  }
  return vhosts_removed;
}

bool RouteConfigUpdateReceiverImpl::updateVhosts(VirtualHostMap& vhosts,
                                                 const VirtualHostRefVector& added_vhosts) {
  bool vhosts_added = false;
  for (const auto& vhost : added_vhosts) {
    auto found = vhosts.find(vhost.get().name());
    if (found != vhosts.end()) {
      vhosts.erase(found);
    }
    vhosts.emplace(vhost.get().name(), vhost.get());
    vhosts_added = true;
  }
  return vhosts_added;
}

absl::StatusOr<VhdsSubscriptionPtr> RouteConfigUpdateReceiverImpl::createVhdsSubscription(
    const envoy::config::route::v3::RouteConfiguration& route_config, Init::Manager& init_manager) {
  return VhdsSubscription::createVhdsSubscription(route_config, factory_context_, stat_prefix_,
                                                  from_rds_, *this, init_manager);
}

void RouteConfigUpdateReceiverImpl::notifyCallback(
    const ConfigImpl& config, const std::string& alias, Event::Dispatcher& thread_local_dispatcher,
    std::weak_ptr<Http::RouteConfigUpdatedCallback> cb) {
  const bool host_exists = config.virtualHostExists(VhdsSubscription::aliasToDomainName(alias));
  const auto status = host_exists ? Envoy::Config::OnDemandDiscoveryStatus::Available
                                  : Envoy::Config::OnDemandDiscoveryStatus::Missing;
  thread_local_dispatcher.post([cb, status] {
    if (auto callback = cb.lock()) {
      (*callback)(status);
    }
  });
}

void RouteConfigUpdateReceiverImpl::onVhdsFailure() {
  auto wildcard_it = requested_vhds_resource_ids_.find(WildcardResourceId);
  if (wildcard_it == requested_vhds_resource_ids_.end() || wildcard_it->second ||
      resource_ids_in_last_update_.contains(std::string(WildcardResourceId))) {
    return;
  }
  requested_vhds_resource_ids_.erase(wildcard_it);
  const auto* config = dynamic_cast<const ConfigImpl*>(parsedConfiguration().get());
  for (auto it = config_update_callbacks_.begin(); it != config_update_callbacks_.end();) {
    if (!requested_vhds_resource_ids_.contains(it->alias_)) {
      if (config != nullptr) {
        notifyCallback(*config, it->alias_, it->thread_local_dispatcher_, it->cb_);
      } else {
        it->thread_local_dispatcher_.post([cb = it->cb_] {
          if (auto callback = cb.lock()) {
            (*callback)(Envoy::Config::OnDemandDiscoveryStatus::Missing);
          }
        });
      }
      it = config_update_callbacks_.erase(it);
    } else {
      ++it;
    }
  }
}

void RouteConfigUpdateReceiverImpl::requestVirtualHostsUpdate(
    const std::string& for_domain, Event::Dispatcher& thread_local_dispatcher,
    std::weak_ptr<Http::RouteConfigUpdatedCallback> route_config_updated_cb) {
  // The RouteConfigUpdateReceiverImpl instance can go away before the dispatcher has a chance to
  // execute the callback. still_alive shared_ptr will be deallocated when the current instance of
  // the RouteConfigUpdateReceiverImpl is deallocated; we rely on a weak_ptr to still_alive flag to
  // determine if the RouteConfigUpdateReceiverImpl instance is still valid.
  factory_context_.mainThreadDispatcher().post(
      [this, maybe_still_alive = std::weak_ptr<bool>(still_alive_), for_domain,
       &thread_local_dispatcher, route_config_updated_cb]() -> void {
        if (!maybe_still_alive.lock()) {
          return;
        }
        const std::string& route_config_name = !base_.warming_state_.route_config_name_.empty()
                                                   ? base_.warming_state_.route_config_name_
                                                   : base_.route_config_name_;
        const std::string alias =
            VhdsSubscription::domainNameToAlias(route_config_name, for_domain);
        // Checked before the initial wildcard latch below, which would otherwise queue the alias
        // and subscribe to it once the wildcard response arrives.
        if (Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_prefix_glob_subscription") &&
            Envoy::Config::Utility::hasPrefixGlobSuffix(alias)) {
          // A host of "*" would make the alias the "<route_config_name>/*" glob, which subscribes
          // to every virtual host of the route configuration. Answer it as not found instead.
          thread_local_dispatcher.post([route_config_updated_cb] {
            if (auto callback = route_config_updated_cb.lock()) {
              (*callback)(Envoy::Config::OnDemandDiscoveryStatus::Missing);
            }
          });
          return;
        }
        if (const auto wildcard_it = requested_vhds_resource_ids_.find(WildcardResourceId);
            wildcard_it != requested_vhds_resource_ids_.end()) {
          if (!wildcard_it->second) {
            config_update_callbacks_.push_back(
                {alias, thread_local_dispatcher, route_config_updated_cb});
            return;
          }
          if (const auto* config = dynamic_cast<const ConfigImpl*>(parsedConfiguration().get());
              config != nullptr && config->virtualHostExists(for_domain)) {
            notifyCallback(*config, alias, thread_local_dispatcher, route_config_updated_cb);
            return;
          }
        }
        if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.vhds_answered_alias_cache") &&
            vhdsResourceIdAnswered(alias)) {
          // The server has already answered for this alias and the published route configuration
          // reflects that answer, so the request can be answered locally. The delta subscription
          // to the alias is persistent: if the virtual host appears or changes later, the server
          // pushes an update on its own.
          const auto config = std::static_pointer_cast<const ConfigImpl>(parsedConfiguration());
          notifyCallback(*config, alias, thread_local_dispatcher, route_config_updated_cb);
          return;
        }
        updateOnDemand(alias);
        config_update_callbacks_.push_back(
            {alias, thread_local_dispatcher, route_config_updated_cb});
      });
}

void RouteConfigUpdateReceiverImpl::onVhdsConfigPublished() {
  const auto& aliases = resourceIdsInLastVhdsUpdate();
  if (auto wildcard_it = requested_vhds_resource_ids_.find(WildcardResourceId);
      wildcard_it != requested_vhds_resource_ids_.end() && !wildcard_it->second &&
      aliases.contains(std::string(WildcardResourceId))) {
    wildcard_it->second = true;
  }
  if (config_update_callbacks_.empty()) {
    return;
  }

  const auto* config = dynamic_cast<const ConfigImpl*>(parsedConfiguration().get());
  if (config == nullptr) {
    return;
  }
  const bool wildcard_answered = vhdsResourceIdAnswered(std::string(WildcardResourceId));
  const bool check_answered_ids =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.vhds_answered_alias_cache");
  // Regular (non-VHDS) updates don't populate aliases fields in resources, but any publish can
  // resolve a queued callback whose alias an earlier update already answered.
  if (aliases.empty() && !check_answered_ids && !wildcard_answered) {
    return;
  }

  // Notifies connections that RouteConfiguration update has been propagated.
  // Callbacks processing is performed in FIFO order. The callback is skipped if alias used in
  // the VHDS update request do not match the aliases in the update response
  for (auto it = config_update_callbacks_.begin(); it != config_update_callbacks_.end();) {
    // A callback is answered by this update if the update carries its alias, by any earlier
    // published update that did, or by the initial wildcard response matching its domain.
    const bool latched_on_wildcard =
        wildcard_answered && !requested_vhds_resource_ids_.contains(it->alias_);
    const bool answered =
        aliases.contains(it->alias_) ||
        (check_answered_ids && vhdsResourceIdAnswered(it->alias_)) ||
        (latched_on_wildcard &&
         config->virtualHostExists(VhdsSubscription::aliasToDomainName(it->alias_)));
    if (answered) {
      notifyCallback(*config, it->alias_, it->thread_local_dispatcher_, it->cb_);
      it = config_update_callbacks_.erase(it);
    } else {
      if (latched_on_wildcard) {
        updateOnDemand(it->alias_);
      }
      it++;
    }
  }
}

} // namespace Router
} // namespace Envoy
