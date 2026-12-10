#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "envoy/rds/config_traits.h"
#include "envoy/rds/route_config_update_receiver.h"
#include "envoy/server/factory_context.h"

#include "source/common/common/logger.h"
#include "source/common/init/manager_impl.h"
#include "source/common/init/watcher_impl.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {
class RouteConfigUpdateReceiverImpl;
}
namespace Rds {

/**
 * Helper that warms up the resources owned by a newly built route configuration and notifies an
 * observer once they are ready.
 *
 * Every update gets its own independent init manager, so that the resources of the new route
 * configuration can be warmed up without interfering with the route configuration that is currently
 * published. The init manager is dropped again once the new route configuration is warmed up, so
 * there is no init manager in between updates.
 *
 * At most one update warms up at a time. An update that arrives while another one is still warming
 * up supersedes it: the superseded update is abandoned and never published.
 */
class ConfigWarmer : protected Logger::Loggable<Logger::Id::rds> {
public:
  ConfigWarmer(Event::Dispatcher& dispatcher, std::function<void()> on_warmed_callback)
      : dispatcher_(dispatcher), on_warmed_callback_(on_warmed_callback) {}

  /**
   * Sets the observer that is notified once an update is warmed up.
   * @param observer supplies the observer. This should have a lifetime that is at least as long as
   * the lifetime of this warmer.
   */
  void setObserver(OptRef<RouteConfigUpdateObserver> observer) { observer_ = observer; }

  /**
   * Creates the init manager that the resources of the update that is about to be built should warm
   * up with. The caller keeps it local until the update is known to be applied, so that an update
   * that turns out to be a no-op leaves a previous update that is still warming up alone.
   * @param update_id identifies the update in the names of the init manager and its watcher.
   */
  std::unique_ptr<Init::ManagerImpl> createInitManager(absl::string_view update_id) {
    return std::make_unique<Init::ManagerImpl>(fmt::format("{} update-init-manager", update_id));
  }

  /**
   * Abort existing warming update to ensure the init watcher will never be notified.
   *
   * NOTE: please ensure this is called before we update the warming state with the new update.
   * Because the destruction of the configuration may trigger the init manager to be notified
   * synchronously and result in the onWarmed being called to a dirty/modifying warming state.
   */
  void abortWarming() {
    if (init_manager_ != nullptr) {
      init_watcher_.reset();
      deferDeleteInitManager();
      update_id_.clear();
    }
  }

  /**
   * Takes ownership of the init manager created by createInitManager(), without starting to warm
   * it up yet. If a previous update is still warming up it is abandoned here, as this update
   * supersedes it. Warming only starts when startWarming() is called, so that the caller can
   * finish applying the update before anything can be published.
   * @param init_manager supplies the init manager of the update that is being applied.
   * @param update_id identifies the update in the names of the init manager and its watcher.
   */
  void updateInitManager(std::unique_ptr<Init::ManagerImpl> init_manager,
                         absl::string_view update_id);

  /**
   * Starts warming up the init manager installed by updateInitManager(). The observer is notified
   * once everything that registered to that init manager is ready. Note that this may happen
   * before this method returns, i.e. synchronously, if there is nothing to warm up.
   */
  void startWarming();

  bool warming() const { return init_manager_ != nullptr; }

  absl::string_view updateId() const { return update_id_; }

private:
  // Called when everything that registered to the init manager of the update that is warming up is
  // ready. Drops the per-update init manager and notifies the observer.
  void onWarmed();

  void deferDeleteInitManager();

  Event::Dispatcher& dispatcher_;
  std::function<void()> on_warmed_callback_;
  OptRef<RouteConfigUpdateObserver> observer_;
  // Init manager that is used to warm up the resources owned by the route configuration of the
  // update that is warming up. Null if no update is warming up.
  std::unique_ptr<Init::ManagerImpl> init_manager_;
  // Watcher that init_manager_ notifies once everything it warms up is ready.
  std::unique_ptr<Init::WatcherImpl> init_watcher_;
  // Identifies the update that is warming up in logs.
  std::string update_id_;
};

// The hashes that tell whether a route configuration changed. The hash of the deterministic
// serialization finds an unchanged route configuration without MessageUtil::hash(), which still
// decides when the bytes differ.
struct ConfigHashes {
  uint64_t hash{};
  uint64_t serialized_hash{};
};

// Hashes and deterministic serialized bytes of a changed route configuration, so callers can
// reuse the serialized bytes when packing the config Any instead of serializing a second time.
struct ChangedConfig {
  ConfigHashes hashes;
  std::string serialized;
};

// The state of one route configuration: the route config Any, route config name,
// the parsed configuration and the bookkeeping that goes with them.
struct WarmingConfigState {
  std::optional<Protobuf::Any> route_config_any_;
  std::string route_config_name_;
  ConfigConstSharedPtr config_;
  std::string version_info_;
  // This will be nullopt if the state is generated from VHDS updates.
  std::optional<ConfigHashes> last_config_hashes_;
  SystemTime last_updated_;

  void clear() {
    route_config_any_.reset();
    route_config_name_.clear();
    config_.reset();
    version_info_.clear();
    last_config_hashes_.reset();
    last_updated_ = SystemTime{};
  }
};

class RouteConfigUpdateReceiverImpl : public RouteConfigUpdateReceiver,
                                      protected Logger::Loggable<Logger::Id::rds> {
public:
  RouteConfigUpdateReceiverImpl(ConfigTraits& config_traits, ProtoTraits& proto_traits,
                                Server::Configuration::ServerFactoryContext& factory_context);
  ~RouteConfigUpdateReceiverImpl() override {
    warmer_.setObserver({});
    warmer_.abortWarming();
  }

  // Returns the hashes and deterministic serialized bytes of a route configuration that differs
  // from the last update, or std::nullopt if it is unchanged. Equal route configurations can
  // serialize differently, so an unchanged one also stores its serialized hash.
  std::optional<ChangedConfig> changedConfigHashes(const Protobuf::Message& rc);
  // Builds a new route configuration and installs the init manager that its resources warm up
  // with, but doesn't warm anything up or publish anything yet. The caller finishes applying the
  // update and then calls startWarming(), which eventually publishes it.
  // If serialized_config is provided, it is moved directly into the stored Any instead of
  // re-serializing route_config_proto.
  void updateConfig(const Protobuf::Message& route_config_proto, std::optional<ConfigHashes> hashes,
                    absl::string_view version_info,
                    std::optional<std::string> serialized_config = std::nullopt);
  // Warms up the route configuration built by the last updateConfig() call and publishes it once
  // it's ready. Note that this may happen before this method returns, i.e. synchronously, if there
  // is nothing to warm up.
  void startWarming() { warmer_.startWarming(); }

  // RouteConfigUpdateReceiver
  absl::Status onRdsUpdate(const Protobuf::Message& rc, const std::string& version_info) override;
  // The subscription gave up without publishing valid configuration.
  // Recorded the same way a successful publish is, because from here on the two are
  // equivalent: in both cases the owning init manager has stopped waiting.
  void onRdsFailure() override { initialized_ = true; }
  void setObserver(OptRef<RouteConfigUpdateObserver> observer) override {
    warmer_.setObserver(observer);
  }
  bool configWarming() const override { return warmer_.warming(); }

  uint64_t configHash() const override { return last_config_hashes_.hash; }
  uint64_t serializedConfigHashForTest() const { return last_config_hashes_.serialized_hash; }
  const std::optional<RouteConfigProvider::ConfigInfo>& configInfo() const override;
  ConfigConstSharedPtr parsedConfiguration() const override { return config_; }
  SystemTime lastUpdated() const override { return last_updated_; }

private:
  friend class Envoy::Router::RouteConfigUpdateReceiverImpl;

  void updateState(Protobuf::Any route_config_any, std::string route_config_name,
                   std::optional<ConfigHashes> hashes, absl::string_view version_info,
                   ConfigConstSharedPtr config,
                   std::unique_ptr<Init::ManagerImpl> update_init_manager, std::string update_id);

  void onConfigWarmed();

  ConfigTraits& config_traits_;
  ProtoTraits& proto_traits_;
  Server::Configuration::ServerFactoryContext& factory_context_;
  TimeSource& time_source_;
  Protobuf::Any route_config_any_;
  std::string route_config_name_;
  ConfigHashes last_config_hashes_;
  SystemTime last_updated_;
  std::optional<RouteConfigProvider::ConfigInfo> config_info_;
  ConfigConstSharedPtr config_;
  ConfigWarmer warmer_;
  WarmingConfigState warming_state_;
  // Whether anything still warms up with this receiver, i.e. whether the owning init manager is
  // still waiting on it. Set once a configuration has been published, and also when the
  // subscription gives up without publishing one - see onRdsFailure(). Note this is NOT the same
  // as "a configuration has been published": readiness can be signalled without one, and an update
  // that arrives afterwards must not hold its configuration back to warm up, because by then
  // nothing is waiting for it and the listener is already serving.
  bool initialized_{false};
};

} // namespace Rds
} // namespace Envoy
