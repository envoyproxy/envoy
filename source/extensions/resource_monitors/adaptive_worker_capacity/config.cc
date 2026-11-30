#include "source/extensions/resource_monitors/adaptive_worker_capacity/config.h"

#include <cmath>
#include <memory>

#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.h"
#include "envoy/registry/registry.h"
#include "envoy/server/factory_context.h"

#include "source/extensions/resource_monitors/adaptive_worker_capacity/adaptive_worker_capacity_monitor.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/refill_rate_controller.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {

namespace {

constexpr absl::Duration kDefaultBucketSize = absl::Milliseconds(200);
constexpr absl::Duration kDefaultRefillRateAdaptationTime = absl::Seconds(1);
constexpr double kDefaultTargetWorkerUtilization = 0.85;
constexpr double kDefaultMinBucketUtilizationForRateIncrease = 0.80;

} // namespace

absl::StatusOr<ParsedAdaptiveWorkerCapacityConfig> parseAdaptiveWorkerCapacityConfig(
    const envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
        AdaptiveWorkerCapacityConfig& config) {
  if (config.has_target_worker_utilization() &&
      std::isnan(config.target_worker_utilization().value())) {
    return absl::InvalidArgumentError("target_worker_utilization must not be NaN");
  }
  if (config.has_min_bucket_utilization_for_rate_increase() &&
      std::isnan(config.min_bucket_utilization_for_rate_increase().value())) {
    return absl::InvalidArgumentError("min_bucket_utilization_for_rate_increase must not be NaN");
  }

  ParsedAdaptiveWorkerCapacityConfig parsed;
  parsed.bucket_size = config.has_bucket_size()
                           ? absl::Seconds(config.bucket_size().seconds()) +
                                 absl::Nanoseconds(config.bucket_size().nanos())
                           : kDefaultBucketSize;
  parsed.controller_options.refill_rate_adaptation_time =
      config.has_refill_rate_adaptation_time()
          ? absl::Seconds(config.refill_rate_adaptation_time().seconds()) +
                absl::Nanoseconds(config.refill_rate_adaptation_time().nanos())
          : kDefaultRefillRateAdaptationTime;
  parsed.controller_options.target_worker_utilization =
      config.has_target_worker_utilization() ? config.target_worker_utilization().value()
                                             : kDefaultTargetWorkerUtilization;
  parsed.controller_options.min_bucket_utilization_for_rate_increase =
      config.has_min_bucket_utilization_for_rate_increase()
          ? config.min_bucket_utilization_for_rate_increase().value()
          : kDefaultMinBucketUtilizationForRateIncrease;
  return parsed;
}

absl::StatusOr<Server::ResourceMonitorPtr>
AdaptiveWorkerCapacityMonitorFactory::createResourceMonitorFromProtoTyped(
    const envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
        AdaptiveWorkerCapacityConfig& config,
    Server::Configuration::ResourceMonitorFactoryContext& /*context*/) {
  auto parsed = parseAdaptiveWorkerCapacityConfig(config);
  if (!parsed.ok()) {
    return parsed.status();
  }

  auto* factory_context = Server::Configuration::ServerFactoryContextInstance::getExisting();
  if (factory_context == nullptr) {
    return absl::InternalError("ServerFactoryContext is not available");
  }

  return std::make_unique<AdaptiveWorkerCapacityMonitor>(
      factory_context->threadLocal(), parsed->bucket_size, parsed->controller_options);
}

/**
 * Static registration for the adaptive worker capacity resource monitor factory. @see
 * RegistryFactory.
 */
REGISTER_FACTORY(AdaptiveWorkerCapacityMonitorFactory,
                 Server::Configuration::ResourceMonitorFactory);

} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
