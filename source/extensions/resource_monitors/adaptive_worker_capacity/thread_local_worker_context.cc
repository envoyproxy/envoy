#include "source/extensions/resource_monitors/adaptive_worker_capacity/thread_local_worker_context.h"

#include <memory>
#include <utility>

#include "envoy/common/time.h"

#include "source/extensions/resource_monitors/adaptive_worker_capacity/dynamic_token_bucket.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/worker_utilization_tracker.h"

#include "absl/base/nullability.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

ThreadLocalWorkerContext::ThreadLocalWorkerContext(
    absl_nonnull std::unique_ptr<WorkerUtilizationTrackerInterface> utilization_tracker,
    absl::Duration bucket_size, const RefillRateControllerOptions& options, TimeSource& time_source)
    : utilization_tracker_(std::move(utilization_tracker)), bucket_(time_source, bucket_size),
      controller_(options, bucket_, *utilization_tracker_, time_source) {}

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
