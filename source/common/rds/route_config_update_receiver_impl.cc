#include "source/common/rds/route_config_update_receiver_impl.h"

#include <functional>

#include "source/common/common/hash.h"
#include "source/common/protobuf/utility.h"
#include "source/common/rds/util.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Rds {

void ConfigWarmer::updateInitManager(std::unique_ptr<Init::ManagerImpl> init_manager,
                                     absl::string_view update_id) {
  ASSERT(init_manager_ == nullptr);
  update_id_ = std::string(update_id);
  // Assigning the watcher first drops the abandoned watcher while its init manager is still around.
  // That is safe, the manager only holds a weak handle to it.
  init_watcher_ = std::make_unique<Init::WatcherImpl>(
      fmt::format("{} update-init-watcher", update_id), [this]() { onWarmed(); });
  init_manager_ = std::move(init_manager);
}

void ConfigWarmer::startWarming() {
  ASSERT(init_manager_ != nullptr);
  // Note this notifies the observer synchronously, i.e. before returning, if there is nothing to
  // warm up. It may therefore drop the init manager and the watcher before returning.
  init_manager_->initialize(*init_watcher_);
}

void ConfigWarmer::onWarmed() {
  abortWarming();

  if (on_warmed_callback_) {
    on_warmed_callback_();
  }

  if (observer_.has_value()) {
    observer_->onConfigWarmed();
  }
}

class DeferredDeleteInitManagerCleanup : public Event::DeferredDeletable {
public:
  DeferredDeleteInitManagerCleanup(std::unique_ptr<Init::ManagerImpl> init_manager)
      : init_manager_(std::move(init_manager)) {}
  ~DeferredDeleteInitManagerCleanup() override = default;

private:
  std::unique_ptr<Init::ManagerImpl> init_manager_;
};

void ConfigWarmer::deferDeleteInitManager() {
  dispatcher_.deferredDelete(
      std::make_unique<DeferredDeleteInitManagerCleanup>(std::move(init_manager_)));
}

RouteConfigUpdateReceiverImpl::RouteConfigUpdateReceiverImpl(
    ConfigTraits& config_traits, ProtoTraits& proto_traits,
    Server::Configuration::ServerFactoryContext& factory_context)
    : config_traits_(config_traits), proto_traits_(proto_traits), factory_context_(factory_context),
      time_source_(factory_context.timeSource()), config_(config_traits_.createNullConfig()),
      warmer_(factory_context_.mainThreadDispatcher(), [this]() { onConfigWarmed(); }) {}

void RouteConfigUpdateReceiverImpl::updateConfig(const Protobuf::Message& route_config_proto,
                                                 std::optional<ConfigHashes> hashes,
                                                 absl::string_view version_info,
                                                 std::optional<std::string> serialized_config) {
  std::string route_config_name = resourceName(proto_traits_, route_config_proto);
  std::string update_id = fmt::format("rds {}:{}", route_config_name, version_info);
  // The init manager is kept local until the new route configuration is known to be built without
  // throwing, so that a rejected update leaves a previous update that is still warming up alone.
  auto update_init_manager = warmer_.createInitManager(update_id);
  auto config =
      config_traits_.createConfig(route_config_proto, factory_context_, *update_init_manager,
                                  false /* not validate unknown cluster */);

  Protobuf::Any route_config_any;
  if (serialized_config.has_value()) {
    MessageUtil::packFromSerialized(route_config_any, route_config_proto,
                                    std::move(*serialized_config));
  } else {
    MessageUtil::packFrom(route_config_any, route_config_proto);
  }
  updateState(std::move(route_config_any), std::move(route_config_name), hashes, version_info,
              std::move(config), std::move(update_init_manager), std::move(update_id));
}

void RouteConfigUpdateReceiverImpl::updateState(
    Protobuf::Any route_config_any, std::string route_config_name,
    std::optional<ConfigHashes> hashes, absl::string_view version_info, ConfigConstSharedPtr config,
    std::unique_ptr<Init::ManagerImpl> update_init_manager, std::string update_id) {
  // Abort a previous warming update first to ensure the init watcher will never be notified when
  // destroying the previous configuration.
  if (warmer_.warming()) {
    ENVOY_LOG(debug, "rds: update {} superseded update {} while it was still warming up", update_id,
              warmer_.updateId());
    warmer_.abortWarming();
  }

  warming_state_.route_config_any_ = std::move(route_config_any);
  warming_state_.route_config_name_ = std::move(route_config_name);
  warming_state_.config_ = std::move(config);
  // If previously, there was a pending RDS update that contains hashes. And then a new VHDS
  // update arrives, the new VHDS update will not contain hashes. In this case, we should keep the
  // last_config_hashes_ in the warming state, so that when the configuration is warmed up,
  // the last_config_hashes_ will be updated to the last RDS update's hashes.
  if (hashes.has_value()) {
    warming_state_.last_config_hashes_ = hashes;
  }
  warming_state_.last_updated_ = time_source_.systemTime();
  warming_state_.version_info_.assign(version_info.data(), version_info.size());

  // The new route configuration has been built but isn't warmed up or published yet. The caller
  // finishes applying the update and then calls startWarming().
  warmer_.updateInitManager(std::move(update_init_manager), std::move(update_id));
}

std::optional<ChangedConfig>
RouteConfigUpdateReceiverImpl::changedConfig(const Protobuf::Message& rc) {
  ConfigHashes& last_config_hashes = warming_state_.last_config_hashes_.has_value()
                                         ? *warming_state_.last_config_hashes_
                                         : last_config_hashes_;
  std::string serialized = MessageUtil::serializeDeterministically(rc);
  const uint64_t serialized_hash = HashUtil::xxHash64(serialized);
  if (serialized_hash == last_config_hashes.serialized_hash) {
    return std::nullopt;
  }
  const uint64_t hash = MessageUtil::hash(rc);
  if (hash == last_config_hashes.hash) {
    // Storing the hash of these bytes lets the next push of the same bytes skip
    // MessageUtil::hash(). MessageUtil::hash() can find a route configuration equal although its
    // bytes differ, for example on a full-proto build when the sender re-encodes an Any payload
    // with its map entries in another order after a restart or an upgrade. Without this, every
    // later push of these bytes would pay for both hashes, which costs more than
    // MessageUtil::hash() alone. A sender that re-encodes on every push pays for both anyway.
    last_config_hashes.serialized_hash = serialized_hash;
    return std::nullopt;
  }
  return ChangedConfig{ConfigHashes{hash, serialized_hash}, std::move(serialized)};
}

// Rds::RouteConfigUpdateReceiver
absl::Status RouteConfigUpdateReceiverImpl::onRdsUpdate(const Protobuf::Message& rc,
                                                        const std::string& version_info) {
  std::optional<ChangedConfig> changed = changedConfig(rc);
  if (!changed.has_value()) {
    // The route configuration is unchanged, so there is nothing to build, warm up or publish. An
    // update that is still warming up is deliberately left alone.
    return absl::OkStatus();
  }

  const bool reuse_serialized =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.rds_reuse_serialized_route_config");
  updateConfig(rc, changed->hashes, version_info,
               reuse_serialized ? std::optional<std::string>(std::move(changed->serialized))
                                : std::nullopt);
  startWarming();
  return absl::OkStatus();
}

void RouteConfigUpdateReceiverImpl::onConfigWarmed() {
  // Mark that we have received at least one valid route configuration update.
  initialized_ = true;

  if (warming_state_.route_config_any_.has_value()) {
    route_config_any_ = std::move(*warming_state_.route_config_any_);
    route_config_name_ = std::move(warming_state_.route_config_name_);
    config_ = std::move(warming_state_.config_);
    // Only update the last config hashes if they were set in the warming state.
    if (warming_state_.last_config_hashes_.has_value()) {
      last_config_hashes_ = warming_state_.last_config_hashes_.value();
    }
    last_updated_ = warming_state_.last_updated_;
    config_info_.emplace(RouteConfigProvider::ConfigInfo{route_config_any_, route_config_name_,
                                                         std::move(warming_state_.version_info_)});
  }
  // Defensively clear the warming state.
  warming_state_.clear();
}

const std::optional<RouteConfigProvider::ConfigInfo>&
RouteConfigUpdateReceiverImpl::configInfo() const {
  return config_info_;
}

} // namespace Rds
} // namespace Envoy
