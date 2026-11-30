#pragma once

#include <functional>
#include <memory>

#include "envoy/event/dispatcher.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/thread_local/thread_local.h"

#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/thread_local_worker_context.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/worker_utilization_tracker.h"

#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

// AdaptiveWorkerCapacityMonitor implements SynchronousFeedbackResourceMonitor using per-worker
// dynamic token buckets whose refill rates adapt to maintain a target worker event-loop
// utilization.
//
// In the hot path:
// - getResourceUsage() is called synchronously by LoadShedPoints on worker threads. It refills
//   tokens, accumulates consumed capacity area, and evaluates bucket pressure, returning the
//   calling worker's consumed burst capacity fraction in [0.0, 1.0] (0.0 when full burst
//   headroom is available, 1.0 when burst capacity is exhausted).
// - onLoadAccepted() is called when a LoadShedPoint does not shed load. It deducts 1 token from
//   the calling worker's token bucket when load is accepted.
//
// In the cold path:
// - updateResourceUsage() is called periodically on the main thread by OverloadManager. It
//   synchronously reports dummy 0.0 pressure to satisfy the OverloadManager resource update cycle
//   and dispatches an event across worker threads to update their refill rates based on epoll
//   utilization and bucket utilization.
class AdaptiveWorkerCapacityMonitor : public Server::SynchronousFeedbackResourceMonitor {
public:
  using UtilizationTrackerFactory =
      std::function<std::unique_ptr<WorkerUtilizationTrackerInterface>(Event::Dispatcher&)>;

  // Constructs an AdaptiveWorkerCapacityMonitor using per-worker TLS contexts.
  // Preconditions:
  // - bucket_size > 0 and finite.
  // - controller_options.refill_rate_adaptation_time > 0 and finite.
  // - controller_options.target_worker_utilization in (0.0, 1.0).
  // - controller_options.min_bucket_utilization_for_rate_increase in [0.0, 1.0].
  // - tracker_factory must be non-null (for the 4-argument overload).
  AdaptiveWorkerCapacityMonitor(ThreadLocal::SlotAllocator& tls, absl::Duration bucket_size,
                                const RefillRateControllerOptions& controller_options);
  AdaptiveWorkerCapacityMonitor(ThreadLocal::SlotAllocator& tls, absl::Duration bucket_size,
                                const RefillRateControllerOptions& controller_options,
                                UtilizationTrackerFactory tracker_factory);
  AdaptiveWorkerCapacityMonitor(const AdaptiveWorkerCapacityMonitor&) = delete;
  AdaptiveWorkerCapacityMonitor& operator=(const AdaptiveWorkerCapacityMonitor&) = delete;

  // Server::SynchronousFeedbackResourceMonitor
  Server::ResourceUsage getResourceUsage() override;
  void onLoadAccepted(absl::string_view) override;
  void updateResourceUsage(Server::ResourceUpdateCallbacks& callbacks) override;

private:
  ThreadLocal::TypedSlotPtr<ThreadLocalWorkerContext> tls_;
};

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
