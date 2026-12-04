#include "source/common/config/worker_config_update_notifier_impl.h"

#include "source/common/common/assert.h"

namespace Envoy {
namespace Config {

SINGLETON_MANAGER_REGISTRATION(worker_config_update_notifier);

WorkerConfigUpdateNotifierImplSharedPtr
WorkerConfigUpdateNotifierImpl::get(Singleton::Manager& singleton_manager) {
  return singleton_manager.getTyped<WorkerConfigUpdateNotifierImpl>(
      SINGLETON_MANAGER_REGISTERED_NAME(worker_config_update_notifier),
      [] { return std::make_shared<WorkerConfigUpdateNotifierImpl>(); }, /*pin=*/true);
}

Common::CallbackHandlePtr
WorkerConfigUpdateNotifierImpl::addCallback(absl::string_view resource_type,
                                            absl::string_view resource_name, Callback callback) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  // Catch up with what is already installed, before the callback can be invoked by notify().
  for (const SourceEntry& entry : sources_) {
    if (entry.resource_type_ == resource_type && entry.resource_name_ == resource_name) {
      entry.source_.reportInstalled(callback);
    }
  }
  return callbacks_.add([resource_type = std::string(resource_type),
                         resource_name = std::string(resource_name),
                         callback = std::move(callback)](const WorkerConfigUpdate& update) {
    if (update.resource_type_ == resource_type && update.resource_name_ == resource_name) {
      callback(update);
    }
  });
}

Common::CallbackHandlePtr WorkerConfigUpdateNotifierImpl::addSource(absl::string_view resource_type,
                                                                    absl::string_view resource_name,
                                                                    const Source& source) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  sources_.push_back({std::string(resource_type), std::string(resource_name), source});
  return std::make_unique<SourceHandle>(sources_, std::prev(sources_.end()));
}

WorkerConfigUpdateNotifierImpl::SourceHandle::~SourceHandle() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  sources_.erase(entry_);
}

void WorkerConfigUpdateNotifierImpl::notify(const WorkerConfigUpdate& update) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  callbacks_.runCallbacks(update);
}

} // namespace Config
} // namespace Envoy
