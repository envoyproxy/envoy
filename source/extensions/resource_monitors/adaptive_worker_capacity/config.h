#pragma once

#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.h"
#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.validate.h"
#include "envoy/server/resource_monitor_config.h"

#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"
#include "source/extensions/resource_monitors/common/factory_base.h"

#include "absl/status/statusor.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

struct ParsedAdaptiveWorkerCapacityConfig {
  absl::Duration bucket_size;
  RefillRateControllerOptions controller_options;
};

// Caller must pass a config validated by Envoy/PGV; checks for NaN and applies field defaults.
absl::StatusOr<ParsedAdaptiveWorkerCapacityConfig> parseAdaptiveWorkerCapacityConfig(
    const envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
        AdaptiveWorkerCapacityConfig& config);

class AdaptiveWorkerCapacityMonitorFactory
    : public Common::FactoryBase<envoy::extensions::resource_monitors::adaptive_worker_capacity::
                                     v3::AdaptiveWorkerCapacityConfig> {
public:
  AdaptiveWorkerCapacityMonitorFactory()
      : FactoryBase("envoy.resource_monitors.adaptive_worker_capacity") {}

private:
  absl::StatusOr<Server::ResourceMonitorPtr> createResourceMonitorFromProtoTyped(
      const envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
          AdaptiveWorkerCapacityConfig& config,
      Server::Configuration::ResourceMonitorFactoryContext& context) override;
};

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
