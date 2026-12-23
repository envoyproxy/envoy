#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk.h"

namespace Envoy {
namespace DynamicModules {

// What the pending_task filters of the test modules share. Their tasks never run, since the host
// test drops what they post, and the host test observes that the owner and all its tasks were
// destroyed. Each task holds the scheduler it was scheduled on, as a task that schedules another
// one does.
class PendingTaskOwner {
public:
  // The mode says when a filter schedules its task, or which object is not created.
  template <class Handle>
  PendingTaskOwner(Handle& handle, std::string mode)
      : mode_(std::move(mode)), get_scheduler_([&handle]() { return handle.getScheduler(); }) {}
  // Runs as part of the destructor of the filter or factory.
  ~PendingTaskOwner();

  const std::string& mode() const { return mode_; }

  void schedule() { schedule(get_scheduler_(), probe_); }

  // What a factory does when it is created.
  void startFactory();

  // What a filter does in its first hook.
  void start();

  // What a filter does in its destroy hook.
  void destroy();

  // What a factory does in its destroy hook.
  void destroyFactory();

private:
  // Counts the owner as released once the owner and its tasks are gone, unless a task that was
  // scheduled while the owner was alive went after it, since what a task captured can refer to it.
  struct Probe {
    ~Probe();
    bool owner_alive = true;
    bool task_outlived_owner = false;
  };

  static void schedule(const std::shared_ptr<Scheduler>& scheduler,
                       const std::shared_ptr<Probe>& probe);

  const std::string mode_;
  const std::function<std::shared_ptr<Scheduler>()> get_scheduler_;
  const std::shared_ptr<Probe> probe_ = std::make_shared<Probe>();
};

template <class FilterImpl, class Filter, class FilterHandle, class Factory, class ConfigHandle>
class PendingTaskFactory : public Factory {
public:
  PendingTaskFactory(ConfigHandle& handle, const std::string& mode) : tasks_(handle, mode) {
    tasks_.startFactory();
  }

  std::unique_ptr<Filter> create(FilterHandle& handle) override {
    if (tasks_.mode() == "no_filter") {
      PendingTaskOwner(handle, tasks_.mode()).schedule();
      return nullptr;
    }
    return std::make_unique<FilterImpl>(handle, tasks_.mode());
  }

protected:
  PendingTaskOwner tasks_;
};

template <class FactoryImpl, class Factory, class ConfigHandle, class ConfigFactory>
class PendingTaskConfigFactory : public ConfigFactory {
public:
  std::unique_ptr<Factory> create(ConfigHandle& handle,
                                  std::string_view mode) override { // NOLINT(std::string_view)
    auto factory = std::make_unique<FactoryImpl>(handle, std::string(mode));
    return mode == "no_config" ? nullptr : std::move(factory);
  }
};

} // namespace DynamicModules
} // namespace Envoy
