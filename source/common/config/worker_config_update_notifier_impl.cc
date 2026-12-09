#include "source/common/config/worker_config_update_notifier_impl.h"

#include "source/common/common/assert.h"
#include "source/common/common/cleanup.h"

namespace Envoy {
namespace Config {

SINGLETON_MANAGER_REGISTRATION(worker_config_update_notifier);

namespace {

class RegistrationHandle : public Common::CallbackHandle {
public:
  explicit RegistrationHandle(std::function<void()> remove) : remove_(std::move(remove)) {}
  ~RegistrationHandle() override {
    ASSERT_IS_MAIN_OR_TEST_THREAD();
    remove_();
  }

private:
  const std::function<void()> remove_;
};

} // namespace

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
  const std::shared_ptr<Registry> registry = registry_;
  Key key{std::string(resource_type), std::string(resource_name)};
  CallbackList& callbacks = registry->callbacks_[key];
  const auto entry = callbacks.insert(callbacks.end(), CallbackEntry{std::move(callback)});
  auto handle = std::make_unique<RegistrationHandle>(
      [registry, key, entry]() { registry->removeCallback(key, entry); });

  if (registry->invoking()) {
    // The callback still receives later updates. It isn't caught up, which could recurse, nor
    // invoked by the notification that is in progress.
    IS_ENVOY_BUG("a worker config update callback was added while callbacks were being invoked");
    return handle;
  }
  // Catch up with what is already installed, before the callback can be invoked by notify(). The
  // callback can't destroy its handle, which it doesn't have yet, so it's invoked unconditionally.
  if (const auto sources = registry->sources_.find(key); sources != registry->sources_.end()) {
    registry->beginInvoking(sources->first, *entry);
    // Ends the invocation even if the callback throws, e.g. when it is added by a listener whose
    // creation fails. Declared after the handle, so that it runs first.
    Cleanup end_invoking([&registry]() { registry->endInvoking(); });
    for (const Source* source : sources->second) {
      source->reportInstalled(entry->callback_);
    }
  }
  return handle;
}

Common::CallbackHandlePtr WorkerConfigUpdateNotifierImpl::addSource(absl::string_view resource_type,
                                                                    absl::string_view resource_name,
                                                                    const Source& source) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  const std::shared_ptr<Registry> registry = registry_;
  Key key{std::string(resource_type), std::string(resource_name)};
  SourceList& sources = registry->sources_[key];
  const auto entry = sources.insert(sources.end(), &source);
  return std::make_unique<RegistrationHandle>([registry, key = std::move(key), entry]() {
    // The callback that is being invoked may be holding a reference to the source's resource, so
    // there is no safe way to continue. Sources of other resources are unaffected.
    RELEASE_ASSERT(
        !registry->invoking() || *registry->invoking_key_ != key,
        "a worker config update source was destroyed while callbacks were being invoked");
    auto bucket = registry->sources_.find(key);
    bucket->second.erase(entry);
    if (bucket->second.empty()) {
      registry->sources_.erase(bucket);
    }
  });
}

void WorkerConfigUpdateNotifierImpl::notify(const WorkerConfigUpdate& update) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  const std::shared_ptr<Registry> registry = registry_;
  if (registry->invoking()) {
    // The callbacks that watch the resource receive its next update instead.
    IS_ENVOY_BUG("a worker config update was notified while callbacks were being invoked");
    return;
  }
  const auto bucket = registry->callbacks_.find(
      Key{std::string(update.resource_type_), std::string(update.resource_name_)});
  if (bucket == registry->callbacks_.end()) {
    return;
  }
  // Only the callbacks that were added before this was called are invoked. Entries aren't erased
  // until endInvoking(), so the iteration stays valid. It's ended even if a callback throws.
  Cleanup end_invoking([&registry]() { registry->endInvoking(); });
  const size_t count = bucket->second.size();
  auto next = bucket->second.begin();
  for (size_t i = 0; i < count; ++i) {
    CallbackEntry& entry = *(next++);
    if (entry.active_) {
      registry->beginInvoking(bucket->first, entry);
      entry.callback_(update);
    }
  }
}

void WorkerConfigUpdateNotifierImpl::Registry::removeCallback(const Key& key,
                                                              CallbackList::iterator entry) {
  entry->active_ = false;
  if (invoking()) {
    // The loop that is invoking callbacks holds iterators into the list, and may be invoking this
    // entry, so it is only erased once the loop is done. A callback may destroy its own handle,
    // but destroying another one's is a bug, although it is handled the same way.
    ENVOY_BUG(invoking_ == &*entry, "a worker config update callback's handle was destroyed "
                                    "while another callback was being invoked");
    removed_while_invoking_.emplace_back(key, entry);
    return;
  }
  auto bucket = callbacks_.find(key);
  bucket->second.erase(entry);
  if (bucket->second.empty()) {
    callbacks_.erase(bucket);
  }
}

void WorkerConfigUpdateNotifierImpl::Registry::beginInvoking(const Key& key,
                                                             const CallbackEntry& entry) {
  invoking_key_ = &key;
  invoking_ = &entry;
}

void WorkerConfigUpdateNotifierImpl::Registry::endInvoking() {
  invoking_ = nullptr;
  invoking_key_ = nullptr;
  std::vector<std::pair<Key, CallbackList::iterator>> removed;
  removed.swap(removed_while_invoking_);
  for (auto& [key, entry] : removed) {
    removeCallback(key, entry);
  }
}

} // namespace Config
} // namespace Envoy
