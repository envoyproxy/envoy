#pragma once

#include <list>
#include <memory>
#include <string>

#include "envoy/config/worker_config_update_notifier.h"
#include "envoy/singleton/instance.h"
#include "envoy/singleton/manager.h"

#include "source/common/common/assert.h"
#include "source/common/common/callback_impl.h"
#include "source/common/config/resource_name.h"

namespace Envoy {
namespace Config {

class WorkerConfigUpdateNotifierImpl;
using WorkerConfigUpdateNotifierImplSharedPtr = std::shared_ptr<WorkerConfigUpdateNotifierImpl>;

/**
 * Server-wide WorkerConfigUpdateNotifier. It is pinned in the singleton manager, so that callbacks
 * stay registered even if no one holds the returned pointer.
 *
 * Subsystems that install resources on the workers register each resource as a Source, so that
 * callbacks that are added after the resource has been installed on every worker are invoked with
 * it right away, and call notify() whenever a new version has been installed on every worker.
 */
class WorkerConfigUpdateNotifierImpl : public WorkerConfigUpdateNotifier,
                                       public Singleton::Instance {
public:
  /**
   * A resource that is installed on the workers.
   */
  class Source {
  public:
    virtual ~Source() = default;

    /**
     * Invokes the callback with the resource if its latest version has been installed on every
     * worker, and does nothing otherwise.
     */
    virtual void reportInstalled(const Callback& callback) const PURE;
  };

  /**
   * @return the server-wide notifier, creating it if needed. Main thread only.
   */
  static WorkerConfigUpdateNotifierImplSharedPtr get(Singleton::Manager& singleton_manager);

  // Config::WorkerConfigUpdateNotifier
  Common::CallbackHandlePtr addCallback(absl::string_view resource_type,
                                        absl::string_view resource_name,
                                        Callback callback) override;

  template <class Proto>
  using TypedCallback =
      std::function<void(const Proto& resource, const WorkerConfigUpdate& update)>;

  /**
   * Like addCallback() above, for the resource type of the given proto, e.g.
   * envoy::config::route::v3::RouteConfiguration, with the installed resource unpacked into it.
   */
  template <class Proto>
  Common::CallbackHandlePtr addCallback(absl::string_view resource_name,
                                        TypedCallback<Proto> callback) {
    return addCallback(getResourceName<Proto>(), resource_name,
                       [callback = std::move(callback)](const WorkerConfigUpdate& update) {
                         Proto resource;
                         if (!update.resource_.UnpackTo(&resource)) {
                           // Callbacks are only invoked for the resource type that they watch.
                           IS_ENVOY_BUG("worker config update doesn't match its resource type");
                           return;
                         }
                         callback(resource, update);
                       });
  }

  /**
   * Registers a resource that is installed on the workers. The source must outlive the returned
   * handle, which unregisters it when destroyed, and the handle must not outlive the notifier.
   * Main thread only.
   */
  Common::CallbackHandlePtr addSource(absl::string_view resource_type,
                                      absl::string_view resource_name, const Source& source);

  /**
   * Invokes the callbacks that watch the updated resource. Main thread only.
   */
  void notify(const WorkerConfigUpdate& update);

private:
  struct SourceEntry {
    const std::string resource_type_;
    const std::string resource_name_;
    const Source& source_;
  };
  using SourceList = std::list<SourceEntry>;

  class SourceHandle : public Common::CallbackHandle {
  public:
    SourceHandle(SourceList& sources, SourceList::iterator entry)
        : sources_(sources), entry_(entry) {}
    ~SourceHandle() override;

  private:
    SourceList& sources_;
    const SourceList::iterator entry_;
  };

  Common::CallbackManager<void, const WorkerConfigUpdate&> callbacks_;
  SourceList sources_;
};

} // namespace Config
} // namespace Envoy
