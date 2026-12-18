#pragma once

#include <functional>
#include <memory>
#include <optional>

#include "envoy/common/callback.h"
#include "envoy/singleton/manager.h"

#include "source/common/config/worker_config_update_notifier_impl.h"
#include "source/common/protobuf/protobuf.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {

/**
 * Tracks when the versions of one xDS resource that a subsystem installs on the workers, with
 * ThreadLocal::TypedSlot::runOnAllThreads(), have been installed on every worker, and notifies the
 * WorkerConfigUpdateNotifier subscribers that watch the resource. Only the latest version is
 * notified: a version that is superseded by a newer one before every worker has installed it is
 * skipped. Once the latest version has been installed on every worker, it is also reported to
 * subscribers that call WorkerConfigUpdateNotifier::CallbackHandle::reportInstalled().
 *
 * A subsystem uses it as follows, on the main thread:
 * - It calls publish() whenever the resource that current_resource returns changes to a new
 *   version, which it then installs on the workers. That includes a version that fails to be
 *   installed, since the workers no longer have what current_resource returns.
 * - It passes completionCallback() as the completion callback of a runOnAllThreads() call that is
 *   issued after every call that installs that version on the workers, e.g. a no-op one. Since each
 *   worker runs what is posted to it in order, the completion callback only runs once every worker
 *   has installed the version.
 *
 * The completion callback does nothing once the tracker is destroyed, so it can safely outlive it.
 */
class WorkerConfigUpdateTracker {
public:
  /**
   * The version of the resource that was last published. The references must stay valid until
   * the resource is published again or the tracker is destroyed.
   */
  struct Resource {
    const Protobuf::Any& resource_;
    absl::string_view version_;
  };

  /**
   * Returns the version of the resource that was last published, or nullopt if there is none.
   */
  using ResourceGetter = std::function<std::optional<Resource>()>;

  /**
   * @param singleton_manager supplies the singleton manager to get the notifier from.
   * @param resource_type supplies the type of the resource, without a type URL prefix.
   * @param resource_name supplies the name of the resource.
   * @param current_resource supplies the version of the resource that was last published. It is
   *        only invoked while the tracker is alive.
   * @param on_workers_updated is invoked whenever a published version has been installed on every
   *        worker, including versions that have been superseded since, e.g. to count them. It is
   *        only invoked while the tracker is alive.
   */
  WorkerConfigUpdateTracker(Singleton::Manager& singleton_manager, absl::string_view resource_type,
                            absl::string_view resource_name, ResourceGetter current_resource,
                            std::function<void()> on_workers_updated);

  /**
   * Marks a new version of the resource as published. See the class comment.
   */
  void publish();

  /**
   * @return the completion callback to pass to a runOnAllThreads() call that is issued after every
   * call that installs the version that was last published on the workers. See the class comment.
   */
  std::function<void()> completionCallback() const;

private:
  class State;

  // Declared before source_handle_, which must be destroyed first.
  const std::shared_ptr<State> state_;
  // Registers state_ with the notifier, so that CallbackHandle::reportInstalled() can report the
  // installed version.
  const ::Envoy::Common::CallbackHandlePtr source_handle_;
};

using WorkerConfigUpdateTrackerPtr = std::unique_ptr<WorkerConfigUpdateTracker>;

} // namespace Config
} // namespace Envoy
