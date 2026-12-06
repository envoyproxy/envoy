#include "source/common/config/worker_config_update_tracker.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"

namespace Envoy {
namespace Config {

class WorkerConfigUpdateTracker::State : public WorkerConfigUpdateNotifierImpl::Source,
                                         public Logger::Loggable<Logger::Id::config> {
public:
  State(WorkerConfigUpdateNotifierImplSharedPtr notifier, absl::string_view resource_type,
        absl::string_view resource_name, ResourceGetter current_resource,
        std::function<void()> on_workers_updated)
      : notifier_(std::move(notifier)), resource_type_(resource_type),
        resource_name_(resource_name), current_resource_(std::move(current_resource)),
        on_workers_updated_(std::move(on_workers_updated)) {}

  void onWorkersUpdated(uint64_t publish_id) {
    on_workers_updated_();
    if (publish_id != publish_id_) {
      // A newer version has been published since. It is notified once every worker has installed
      // it in turn.
      ENVOY_LOG(debug, "{} '{}' installed on all workers after being superseded", resource_type_,
                resource_name_);
      return;
    }
    ENVOY_LOG(debug, "{} '{}' installed on all workers", resource_type_, resource_name_);
    installed_publish_id_ = publish_id;
    reportInstalled([this](const WorkerConfigUpdate& update) { notifier_->notify(update); });
  }

  // WorkerConfigUpdateNotifierImpl::Source
  void reportInstalled(const WorkerConfigUpdateNotifier::Callback& callback) const override {
    // Publish IDs start at 1, so nothing has been installed while the publish ID is 0.
    if (publish_id_ == 0 || installed_publish_id_ != publish_id_) {
      return;
    }
    const std::optional<Resource> resource = current_resource_();
    if (!resource.has_value()) {
      IS_ENVOY_BUG(fmt::format("{} '{}' installed on all workers isn't available", resource_type_,
                               resource_name_));
      return;
    }
    callback(
        {resource_type_, resource_name_, resource->version_, resource->resource_, resource->hash_});
  }

  const WorkerConfigUpdateNotifierImplSharedPtr notifier_;
  const std::string resource_type_;
  const std::string resource_name_;
  const ResourceGetter current_resource_;
  const std::function<void()> on_workers_updated_;
  // Identifies the version that was last published.
  uint64_t publish_id_{0};
  // The publish ID of the version that was last installed on every worker.
  uint64_t installed_publish_id_{0};
};

WorkerConfigUpdateTracker::WorkerConfigUpdateTracker(Singleton::Manager& singleton_manager,
                                                     absl::string_view resource_type,
                                                     absl::string_view resource_name,
                                                     ResourceGetter current_resource,
                                                     std::function<void()> on_workers_updated)
    : state_(std::make_shared<State>(WorkerConfigUpdateNotifierImpl::get(singleton_manager),
                                     resource_type, resource_name, std::move(current_resource),
                                     std::move(on_workers_updated))),
      source_handle_(state_->notifier_->addSource(resource_type, resource_name, *state_)) {}

void WorkerConfigUpdateTracker::publish() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  ++state_->publish_id_;
}

std::function<void()> WorkerConfigUpdateTracker::completionCallback() const {
  // The completion callback runs on the main thread once every worker is done, which may be after
  // the tracker is destroyed, so the state is only weakly referenced.
  return [weak_state = std::weak_ptr<State>(state_), publish_id = state_->publish_id_]() {
    if (const auto state = weak_state.lock(); state != nullptr) {
      state->onWorkersUpdated(publish_id);
    }
  };
}

} // namespace Config
} // namespace Envoy
