#include "test/extensions/dynamic_modules/test_data/cpp/pending_task.h"

#include <cstdint>
#include <cstdlib>
#include <stdexcept>

namespace Envoy {
namespace DynamicModules {
namespace {

uint32_t released_owners = 0;
std::function<void()> late;

} // namespace

PendingTaskOwner::Probe::~Probe() {
  if (!task_outlived_owner) {
    released_owners++;
  }
}

PendingTaskOwner::~PendingTaskOwner() {
  // The module destroys an owner it does not return, before the SDK can drop its tasks.
  probe_->owner_alive = mode_ == "no_filter" || mode_ == "no_config";
  if (mode_ == "before_destroy" || mode_ == "in_destructor") {
    schedule();
  }
}

void PendingTaskOwner::schedule(const std::shared_ptr<Scheduler>& scheduler,
                                const std::shared_ptr<Probe>& probe) {
  std::shared_ptr<void> order_check;
  if (probe->owner_alive) {
    order_check = std::shared_ptr<void>(nullptr, [probe](void*) {
      if (!probe->owner_alive) {
        probe->task_outlived_owner = true;
      }
    });
  }
  scheduler->schedule([scheduler, probe, order_check]() { std::abort(); });
}

void PendingTaskOwner::startFactory() {
  if (mode_ != "in_destructor") {
    schedule();
  }
}

void PendingTaskOwner::start() {
  if (mode_ == "before_destroy") {
    schedule();
  } else if (mode_ == "after_destroy") {
    late = [scheduler = get_scheduler_(), probe = probe_]() { schedule(scheduler, probe); };
  }
}

void PendingTaskOwner::destroy() {
  if (mode_ == "in_destroy" || mode_ == "throw_in_destroy") {
    schedule();
  }
  if (mode_ == "throw_in_destroy") {
    throw std::runtime_error("throw_in_destroy");
  }
}

void PendingTaskOwner::destroyFactory() {
  if (mode_ != "in_destructor") {
    schedule();
  }
  if (mode_ == "throw_in_destroy") {
    throw std::runtime_error("throw_in_destroy");
  }
}

} // namespace DynamicModules
} // namespace Envoy

// Runs what a filter left for after its destruction, then reports whether count owners were
// released and takes them off the total if so.
extern "C" bool dynamic_module_test_take_released_owners(uint32_t count) {
  if (auto func = std::exchange(Envoy::DynamicModules::late, nullptr)) {
    func();
  }
  if (Envoy::DynamicModules::released_owners < count) {
    return false;
  }
  Envoy::DynamicModules::released_owners -= count;
  return true;
}
