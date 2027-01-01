#pragma once

#include <chrono>
#include <utility>

#include "envoy/extensions/queue_policy/codel/v3/codel.pb.h"
#include "envoy/extensions/queue_policy/codel/v3/codel.pb.validate.h"

#include "source/common/config/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/queue_policy/codel_queue.h"
#include "source/common/queue_policy/fifo_queue_policy.h"
#include "source/common/queue_policy/queue_policy_base.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "fmt/format.h"

namespace Envoy {
namespace Extensions {
namespace QueuePolicy {

template <class ItemType> class CodelQueueFactory : public QueuePolicyFactory<ItemType> {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::queue_policy::codel::v3::CodelQueuePolicyConfig>();
  }

  absl::StatusOr<QueuePolicyUniquePtr<ItemType>>
  createQueuePolicy(const Protobuf::Message& config, const std::string& stat_prefix,
                    ProtobufMessage::ValidationVisitor& validation_visitor) override {
    return createQueuePolicyTyped(
        MessageUtil::downcastAndValidate<
            const envoy::extensions::queue_policy::codel::v3::CodelQueuePolicyConfig&>(
            config, validation_visitor),
        stat_prefix, validation_visitor);
  }

  std::string name() const override { return "envoy.queue_policy.codel"; }

private:
  static absl::StatusOr<std::chrono::nanoseconds>
  toNanoseconds(const Protobuf::Duration& duration) {
    // Avoid throwing from what is otherwise a status-returning factory path; retain the
    // sub-millisecond remainder.
    const absl::StatusOr<uint64_t> millis = DurationUtil::durationToMillisecondsNoThrow(duration);
    RETURN_IF_NOT_OK(millis.status());
    return std::chrono::milliseconds(*millis) +
           std::chrono::nanoseconds(duration.nanos() % 1000000);
  }

  absl::StatusOr<QueuePolicyUniquePtr<ItemType>> createQueuePolicyTyped(
      const envoy::extensions::queue_policy::codel::v3::CodelQueuePolicyConfig& config,
      const std::string& stat_prefix, ProtobufMessage::ValidationVisitor& validation_visitor) {
    const absl::StatusOr<std::chrono::nanoseconds> target_delay_or_error =
        config.has_target_delay()
            ? toNanoseconds(config.target_delay())
            : absl::StatusOr<std::chrono::nanoseconds>(std::chrono::milliseconds(5));
    RETURN_IF_NOT_OK(target_delay_or_error.status());
    const std::chrono::nanoseconds target_delay = *target_delay_or_error;

    const absl::StatusOr<std::chrono::nanoseconds> interval_or_error =
        config.has_interval()
            ? toNanoseconds(config.interval())
            : absl::StatusOr<std::chrono::nanoseconds>(std::chrono::milliseconds(100));
    RETURN_IF_NOT_OK(interval_or_error.status());
    const std::chrono::nanoseconds interval = *interval_or_error;

    if (interval <= target_delay) {
      return absl::InvalidArgumentError("CoDel interval must be greater than target_delay");
    }

    QueuePolicyUniquePtr<ItemType> underlying_queue;
    if (!config.has_underlying_queue_policy()) {
      underlying_queue = std::make_unique<FifoQueue<ItemType>>();
    } else {
      const auto& policy_config = config.underlying_queue_policy();
      QueuePolicyFactory<ItemType>* factory =
          Config::Utility::getFactory<QueuePolicyFactory<ItemType>>(policy_config);
      if (factory == nullptr) {
        factory =
            Config::Utility::getFactoryByName<QueuePolicyFactory<ItemType>>(policy_config.name());
      }
      if (factory == nullptr) {
        return absl::InvalidArgumentError(
            fmt::format("Didn't find a registered queue policy implementation for name: '{}'",
                        policy_config.name()));
      }
      if (factory->name() == name()) {
        return absl::InvalidArgumentError("CoDel queue policies cannot be nested");
      }

      ProtobufTypes::MessagePtr factory_config = factory->createEmptyConfigProto();
      RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(policy_config.typed_config(),
                                                              validation_visitor, *factory_config));
      auto queue = factory->createQueuePolicy(*factory_config, stat_prefix, validation_visitor);
      RETURN_IF_NOT_OK(queue.status());
      underlying_queue = std::move(queue.value());
    }

    return std::make_unique<CodelQueue<ItemType>>(std::move(underlying_queue), target_delay,
                                                  interval);
  }
};

} // namespace QueuePolicy
} // namespace Extensions
} // namespace Envoy
