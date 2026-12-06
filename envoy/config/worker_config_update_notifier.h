#pragma once

#include <cstdint>
#include <functional>

#include "envoy/common/callback.h"
#include "envoy/common/pure.h"

#include "source/common/protobuf/protobuf.h"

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
  // A hash of the installed resource, as computed by the subsystem that installed it. It is only
  // meaningful for comparing versions of the same resource.
  uint64_t hash_;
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
 * Callbacks are invoked on the main thread. Callbacks must be added, and their handles destroyed,
 * on the main thread as well.
 */
class WorkerConfigUpdateNotifier {
public:
  using Callback = std::function<void(const WorkerConfigUpdate&)>;

  virtual ~WorkerConfigUpdateNotifier() = default;

  /**
   * Adds a callback that is invoked whenever a new version of the given resource has been
   * installed on every worker. If the latest version of the resource has already been installed on
   * every worker, the callback is also invoked with it before this returns, so that subscribers
   * that are added late don't have to wait for the next version.
   * @param resource_type supplies the type of the resource to watch, without a type URL prefix.
   * @param resource_name supplies the name of the resource to watch.
   * @param callback supplies the callback.
   * @return a handle that removes the callback when destroyed.
   */
  virtual Common::CallbackHandlePtr addCallback(absl::string_view resource_type,
                                                absl::string_view resource_name,
                                                Callback callback) PURE;
};

} // namespace Config
} // namespace Envoy
