#include "source/extensions/resource_monitors/adaptive_worker_capacity/adaptive_worker_capacity_monitor.h"

#include <functional>
#include <memory>
#include <utility>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/assert.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/thread_local_worker_context.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/worker_utilization_tracker.h"

#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

AdaptiveWorkerCapacityMonitor::AdaptiveWorkerCapacityMonitor(
    ThreadLocal::SlotAllocator& tls, absl::Duration bucket_size,
    const RefillRateControllerOptions& controller_options)
    : AdaptiveWorkerCapacityMonitor(tls, bucket_size, controller_options,
                                    [](Event::Dispatcher& dispatcher) {
                                      return std::make_unique<WorkerUtilizationTracker>(dispatcher);
                                    }) {}

AdaptiveWorkerCapacityMonitor::AdaptiveWorkerCapacityMonitor(
    ThreadLocal::SlotAllocator& tls, absl::Duration bucket_size,
    const RefillRateControllerOptions& controller_options,
    UtilizationTrackerFactory tracker_factory)
    : tls_(ThreadLocal::TypedSlot<ThreadLocalWorkerContext>::makeUnique(tls)) {
  ASSERT(bucket_size > absl::ZeroDuration() && bucket_size < absl::InfiniteDuration());
  ASSERT(controller_options.refill_rate_adaptation_time > absl::ZeroDuration() &&
         controller_options.refill_rate_adaptation_time < absl::InfiniteDuration());
  ASSERT(controller_options.target_worker_utilization > 0.0 &&
         controller_options.target_worker_utilization < 1.0);
  ASSERT(controller_options.min_bucket_utilization_for_rate_increase >= 0.0 &&
         controller_options.min_bucket_utilization_for_rate_increase <= 1.0);
  ASSERT(tracker_factory != nullptr);
  // tracker_factory is captured by value.
  tls_->set(
      [tracker_factory = std::move(tracker_factory), bucket_size, options = controller_options](
          Event::Dispatcher& dispatcher) -> std::shared_ptr<ThreadLocalWorkerContext> {
        // Only initialize per-worker state on worker threads ("worker_<id>"); non-worker threads
        // such as main_thread have no data plane.
        if (!dispatcher.workerId().has_value()) {
          return nullptr;
        }
        auto tracker = tracker_factory(dispatcher);
        ASSERT(tracker != nullptr);
        return std::make_shared<ThreadLocalWorkerContext>(std::move(tracker), bucket_size, options,
                                                          dispatcher.timeSource());
      });
}

Server::ResourceUsage AdaptiveWorkerCapacityMonitor::getResourceUsage() {
  if (tls_->currentThreadRegistered()) {
    if (auto context = tls_->get(); context.has_value()) {
      return context->getResourceUsage();
    }
  }
  return Server::ResourceUsage{0.0};
}

void AdaptiveWorkerCapacityMonitor::onLoadAccepted(absl::string_view) {
  if (tls_->currentThreadRegistered()) {
    if (auto context = tls_->get(); context.has_value()) {
      context->onLoadAccepted();
    }
  }
}

void AdaptiveWorkerCapacityMonitor::updateResourceUsage(
    Server::ResourceUpdateCallbacks& callbacks) {
  if (!tls_->isShutdown()) {
    tls_->runOnAllThreads([](OptRef<ThreadLocalWorkerContext> context) {
      if (context.has_value()) {
        context->updateRefillRate();
      }
    });
  }
  // Invoke callback last so reentrant monitor destruction inside onSuccess is safe.
  callbacks.onSuccess(Server::ResourceUsage{0.0});
}

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
