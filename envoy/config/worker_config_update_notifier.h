#pragma once

#include <functional>
#include <memory>

#include "envoy/common/callback.h"
#include "envoy/common/pure.h"

#include "source/common/common/assert.h"
#include "source/common/protobuf/protobuf.h"

#include "absl/base/attributes.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {

/**
 * An xDS resource that has been installed on the main thread and on every worker thread. All
 * references are only valid for the duration of the callback that receives it.
 */
struct WorkerConfigUpdate {
  // The resource type, without a type URL prefix, e.g. "envoy.config.route.v3.RouteConfiguration".
  absl::string_view resource_type_;
  // The name of the resource.
  absl::string_view resource_name_;
  // The xDS version that supplied the resource.
  absl::string_view version_;
  // The installed resource.
  const Protobuf::Any& resource_;
};

/**
 * Notifies subscribers once an xDS resource has been installed on every worker thread, after which
 * new work on any worker uses it.
 *
 * Only the latest version of a resource is notified: a version that is superseded by a newer one
 * before every worker has installed it is skipped, since the newer one is notified once it has been
 * installed in turn. Versions that are never installed, e.g. because they are rejected or don't
 * change the resource, aren't notified either.
 *
 * Callbacks are invoked on the main thread. Callbacks must be added, reported to and have their
 * handles destroyed on the main thread as well.
 *
 * Versions that are installed at startup are only notified once the workers have started, after
 * server initialization, since the workers only install them then. A subscriber must therefore not
 * hold up initialization, e.g. with an init target, until it is notified or reported to.
 *
 * While a callback runs, it may destroy its own handle, after which it isn't invoked again. A
 * callback must not:
 * - add callbacks, call CallbackHandle::reportInstalled(), or destroy the handles of other
 *   callbacks;
 * - destroy the resources that are being notified, e.g. by synchronously removing the listener that
 *   owns an RDS route configuration;
 * - cause another notification, e.g. by synchronously installing an update.
 * Post to the main thread's dispatcher to do any of these.
 */
class WorkerConfigUpdateNotifier {
public:
  using Callback = std::function<void(const WorkerConfigUpdate&)>;

  /**
   * Removes its callback when destroyed.
   */
  class CallbackHandle : public Common::CallbackHandle {
  public:
    /**
     * Invokes the callback with the latest version of the resource from each source, if that
     * version has been installed on every worker. The callback may already have received it. The
     * callback is invoked before this returns, and may destroy this handle. Must not be called
     * while callbacks are being invoked. Keep the handle to receive later updates: e.g. calling
     * this directly on the handle that addCallback() returns, without storing it, reports once and
     * then removes the callback.
     */
    virtual void reportInstalled() PURE;
  };
  using CallbackHandlePtr = std::unique_ptr<CallbackHandle>;

  virtual ~WorkerConfigUpdateNotifier() = default;

  /**
   * Adds a callback that is invoked whenever a new version of the given resource has been
   * installed on every worker from now on. To also receive the version that is already installed,
   * call CallbackHandle::reportInstalled(). Distinct config sources with the same type and name fan
   * out to the same subscribers. See the class comment for what a callback may do while it runs.
   * @param resource_type supplies the type of the resource to watch, without a type URL prefix.
   * @param resource_name supplies the name of the resource to watch.
   * @param callback supplies the callback.
   * @return a handle that removes the callback when destroyed.
   */
  ABSL_MUST_USE_RESULT virtual CallbackHandlePtr addCallback(absl::string_view resource_type,
                                                             absl::string_view resource_name,
                                                             Callback callback) PURE;

  template <class Proto>
  using TypedCallback =
      std::function<void(const Proto& resource, const WorkerConfigUpdate& update)>;

  /** Like addCallback(), with the installed resource unpacked into the given proto type. */
  template <class Proto>
  ABSL_MUST_USE_RESULT CallbackHandlePtr addCallback(absl::string_view resource_name,
                                                     TypedCallback<Proto> callback) {
    return addCallback(createReflectableMessage(Proto())->GetDescriptor()->full_name(),
                       resource_name,
                       [callback = std::move(callback)](const WorkerConfigUpdate& update) {
                         Proto resource;
                         if (!update.resource_.UnpackTo(&resource)) {
                           IS_ENVOY_BUG("worker config update doesn't match its resource type");
                           return;
                         }
                         callback(resource, update);
                       });
  }
};

} // namespace Config
} // namespace Envoy
