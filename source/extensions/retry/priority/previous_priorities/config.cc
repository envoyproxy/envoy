#include "source/extensions/retry/priority/previous_priorities/config.h"

#include <memory>

#include "envoy/extensions/retry/priority/previous_priorities/v3/previous_priorities_config.pb.h"
#include "envoy/extensions/retry/priority/previous_priorities/v3/previous_priorities_config.pb.validate.h"
#include "envoy/registry/registry.h"
#include "envoy/upstream/retry.h"

#include "source/common/common/thread.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace Retry {
namespace Priority {

absl::StatusOr<Upstream::RetryPriorityFactoryCb>
PreviousPrioritiesRetryPriorityFactory::createRetryPriorityFactoryCb(
    const Protobuf::Message& config, ProtobufMessage::ValidationVisitor& validation_visitor) {
  const auto* typed_config = Envoy::Protobuf::DynamicCastMessage<
      const envoy::extensions::retry::priority::previous_priorities::v3::PreviousPrioritiesConfig>(
      &config);
  if (typed_config == nullptr) {
    return absl::InvalidArgumentError(absl::StrCat("Invalid config type '", config.GetTypeName(),
                                                   "' for PreviousPrioritiesRetryPriorityFactory"));
  }

  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.validate_retry_priority_config_at_load")) {
    return
        [typed_config = *typed_config](uint32_t max_retries) -> Upstream::RetryPrioritySharedPtr {
          MessageUtil::validate(typed_config, ProtobufMessage::getNullValidationVisitor());
          return std::make_shared<PreviousPrioritiesRetryPriority>(typed_config.update_frequency(),
                                                                   max_retries);
        };
  }

  // Convert validation exceptions to an error status instead of letting MessageUtil::validate()
  // throw: RetryPolicyImpl::create() can also run on worker threads (for example via
  // Http::AsyncClient in filters such as gcp_authn), where throwing is unsafe and
  // TRY_ASSERT_MAIN_THREAD would trip.
  TRY_NEEDS_AUDIT { MessageUtil::validate(*typed_config, validation_visitor); }
  END_TRY CATCH(const EnvoyException& e, { return absl::InvalidArgumentError(e.what()); });
  const uint32_t update_frequency = typed_config->update_frequency();
  return [update_frequency](uint32_t max_retries) -> Upstream::RetryPrioritySharedPtr {
    return std::make_shared<PreviousPrioritiesRetryPriority>(update_frequency, max_retries);
  };
}

REGISTER_FACTORY(PreviousPrioritiesRetryPriorityFactory, Upstream::RetryPriorityFactory);

} // namespace Priority
} // namespace Retry
} // namespace Extensions
} // namespace Envoy
