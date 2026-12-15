#pragma once

#include <functional>
#include <memory>
#include <optional>

#include "envoy/common/time.h"
#include "envoy/rds/config.h"

#include "source/common/protobuf/protobuf.h"

namespace Envoy {
namespace Rds {

/**
 * A provider for constant route configurations.
 */
class RouteConfigProvider {
public:
  struct ConfigInfo {
    // The route configuration as a Protobuf::Any. Do not hold this reference beyond the caller of
    // configInfo()'s scope.
    const Protobuf::Any& config_;

    // The name of the route configuration.
    const std::string name_;

    // The discovery version that supplied this route. This will be set to "" in the case of
    // static clusters.
    const std::string version_;
  };

  virtual ~RouteConfigProvider() = default;

  /**
   * @return ConfigConstSharedPtr a route configuration for use during a single request. The
   * returned config may be different on a subsequent call, so a new config should be acquired for
   * each request flow.
   */
  virtual ConfigConstSharedPtr config() const PURE;

  /**
   * @return the configuration information for the currently loaded route configuration. Note that
   * if the provider has not yet performed an initial configuration load, no information will be
   * returned.
   */
  virtual const std::optional<ConfigInfo>& configInfo() const PURE;

  /**
   * @return the last time this RouteConfigProvider was updated. Used for config dumps.
   */
  virtual SystemTime lastUpdated() const PURE;

  /**
   * Callback used to notify RouteConfigProvider about configuration changes.
   * @return Status indicating if the call was successful or had graceful error handling.
   *
   * NOTE: a non-OK status does NOT affect xDS configuration loading. This runs after the route
   * configuration has been warmed up, which publishes it regardless of the result, and it is not
   * necessarily called on the xDS update call stack - an update that warms up asynchronously
   * completes long after the xDS response was accepted - so there is nothing left to reject. A
   * failure is only logged as a warning.
   */
  virtual absl::Status onConfigUpdate() PURE;

  /**
   * Invokes complete on the main thread once every worker has run everything that was posted to it
   * before this call, i.e. the update that onConfigUpdate() installed and anything that the
   * subscription's hooks posted after it. Called on the main thread by the subscription after each
   * successful onConfigUpdate(). A provider that an RdsRouteConfigSubscription holds must override
   * this, since the default never invokes complete, so the update is never notified to
   * Config::WorkerConfigUpdateNotifier subscribers.
   * @param complete supplies the callback to invoke once every worker is done.
   */
  virtual void onConfigUpdateComplete(const std::function<void()>& /*complete*/) {}
};

using RouteConfigProviderPtr = std::unique_ptr<RouteConfigProvider>;
using RouteConfigProviderSharedPtr = std::shared_ptr<RouteConfigProvider>;

} // namespace Rds
} // namespace Envoy
