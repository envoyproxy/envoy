#pragma once

#include <list>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/worker_config_update_notifier.h"
#include "envoy/singleton/instance.h"
#include "envoy/singleton/manager.h"

#include "absl/base/attributes.h"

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
     * worker, and does nothing otherwise. The callback runs synchronously, and must not destroy
     * this source, see WorkerConfigUpdateNotifier.
     */
    virtual void reportInstalled(const Callback& callback) const PURE;
  };

  /**
   * @return the server-wide notifier, creating it if needed. Main thread only.
   */
  static WorkerConfigUpdateNotifierImplSharedPtr get(Singleton::Manager& singleton_manager);

  // Config::WorkerConfigUpdateNotifier
  ABSL_MUST_USE_RESULT Common::CallbackHandlePtr addCallback(absl::string_view resource_type,
                                                             absl::string_view resource_name,
                                                             Callback callback) override;

  using WorkerConfigUpdateNotifier::addCallback;

  /**
   * Registers a resource that is installed on the workers. The source must outlive the returned
   * handle, which unregisters it when destroyed. The handle must not be destroyed while callbacks
   * that watch the same resource type and name are being invoked, since they may be invoked with
   * the source's resource. Main thread only.
   */
  ABSL_MUST_USE_RESULT Common::CallbackHandlePtr
  addSource(absl::string_view resource_type, absl::string_view resource_name, const Source& source);

  /**
   * Invokes the callbacks that watch the updated resource. A notification that is made while
   * callbacks are being invoked is a bug, and is dropped. Main thread only.
   */
  void notify(const WorkerConfigUpdate& update);

private:
  using Key = std::pair<std::string, std::string>;
  struct CallbackEntry {
    Callback callback_;
    // Cleared when the handle is destroyed. An entry whose handle is destroyed while callbacks are
    // being invoked is only erased once they are done.
    bool active_{true};
  };
  using CallbackList = std::list<CallbackEntry>;
  using SourceList = std::list<const Source*>;

  // Shared with the handles, so that they can outlive the notifier.
  struct Registry {
    void removeCallback(const Key& key, CallbackList::iterator entry);
    bool invoking() const { return invoking_ != nullptr; }
    // Marks the callback as being invoked for the resource with the given key.
    void beginInvoking(const Key& key, const CallbackEntry& entry);
    // Erases the entries whose handles were destroyed while callbacks were being invoked.
    void endInvoking();

    // Node-based, so that buckets are stable while their callbacks are invoked.
    std::map<Key, CallbackList> callbacks_;
    std::map<Key, SourceList> sources_;
    // The callback that is being invoked, if any, and the key of the resource that it's invoked
    // for, which points into one of the maps above.
    const CallbackEntry* invoking_{nullptr};
    const Key* invoking_key_{nullptr};
    std::vector<std::pair<Key, CallbackList::iterator>> removed_while_invoking_;
  };
  const std::shared_ptr<Registry> registry_{std::make_shared<Registry>()};
};

} // namespace Config
} // namespace Envoy
