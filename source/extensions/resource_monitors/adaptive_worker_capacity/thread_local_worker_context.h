#pragma once

#include <memory>

#include "envoy/common/time.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/thread_local/thread_local_object.h"

#include "source/extensions/resource_monitors/adaptive_worker_capacity/dynamic_token_bucket.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/worker_utilization_tracker.h"

#include "absl/base/nullability.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

// Holds the per-worker adaptive worker capacity monitoring components.
//
// This class is not thread-safe; all calls to its interface must be posted to or executed on its
// host dispatcher thread.
class ThreadLocalWorkerContext : public ThreadLocal::ThreadLocalObject {
public:
  // `utilization_tracker` must be non-null.
  ThreadLocalWorkerContext(
      absl_nonnull std::unique_ptr<WorkerUtilizationTrackerInterface> utilization_tracker,
      absl::Duration bucket_size, const RefillRateControllerOptions& options,
      TimeSource& time_source);

  Server::ResourceUsage getResourceUsage() { return bucket_.getResourceUsage(); }

  void onLoadAccepted() { bucket_.onLoadAccepted(); }

  void updateRefillRate() { controller_.updateRefillRate(); }

private:
  std::unique_ptr<WorkerUtilizationTrackerInterface> utilization_tracker_;
  DynamicTokenBucket bucket_;
  RefillRateController controller_;
};

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
