#include "source/common/router/retry_policy_impl.h"

#include <memory>
#include <string>
#include <utility>

#include "envoy/registry/registry.h"
#include "envoy/router/retry.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/common/logger.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/reset_header_parser.h"
#include "source/common/router/retry_state_impl.h"
#include "source/common/upstream/retry_factory.h"

#include "absl/strings/str_join.h"

namespace Envoy {
namespace Router {

absl::StatusOr<std::shared_ptr<RetryPolicyImpl>>
RetryPolicyImpl::create(const envoy::config::route::v3::RetryPolicy& retry_policy,
                        ProtobufMessage::ValidationVisitor& validation_visitor,
                        Server::Configuration::CommonFactoryContext& common_context) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::shared_ptr<RetryPolicyImpl>(
      new RetryPolicyImpl(retry_policy, validation_visitor, common_context, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

absl::StatusOr<RetryPolicyConstSharedPtr> RetryPolicyImpl::createFromTypedConfig(
    const Protobuf::Any& typed_config, ProtobufMessage::ValidationVisitor& validation_visitor,
    Server::Configuration::CommonFactoryContext& common_context) {
  auto type_or_error = Envoy::Config::Utility::getFactoryTypeOrStatus(typed_config);
  RETURN_IF_NOT_OK_REF(type_or_error.status());
  auto* factory =
      type_or_error->empty()
          ? nullptr
          : Registry::FactoryRegistry<RetryPolicyFactory>::getFactoryByType(*type_or_error);
  if (factory == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("Didn't find a registered RetryPolicyFactory implementation for type: '{}'",
                    *type_or_error));
  }
  ProtobufTypes::MessagePtr config = factory->createEmptyConfigProto();
  if (config == nullptr || config->GetTypeName() == "google.protobuf.Empty") {
    return absl::InvalidArgumentError(fmt::format(
        "Invalid empty config proto from RetryPolicyFactory for type: '{}'", *type_or_error));
  }
  RETURN_IF_NOT_OK(
      Envoy::Config::Utility::translateOpaqueConfig(typed_config, validation_visitor, *config));
  auto policy_or_error = factory->createRetryPolicy(*config, validation_visitor, common_context);
  RETURN_IF_NOT_OK_REF(policy_or_error.status());
  if (*policy_or_error == nullptr) {
    return absl::InvalidArgumentError(
        fmt::format("RetryPolicyFactory returned null policy for type: '{}'", *type_or_error));
  }
  return policy_or_error;
}

RetryPolicyConstSharedPtr RetryPolicyImpl::DefaultRetryPolicy = std::make_shared<RetryPolicyImpl>();

RetryPolicyImpl::RetryPolicyImpl(const envoy::config::route::v3::RetryPolicy& retry_policy,
                                 ProtobufMessage::ValidationVisitor& validation_visitor,
                                 Server::Configuration::CommonFactoryContext& common_context,
                                 absl::Status& creation_status)
    : retriable_headers_(Http::HeaderUtility::buildHeaderMatcherVector(
          retry_policy.retriable_headers(), common_context)),
      retriable_request_headers_(Http::HeaderUtility::buildHeaderMatcherVector(
          retry_policy.retriable_request_headers(), common_context)),
      refresh_cluster_on_retry_(retry_policy.refresh_cluster_on_retry()),
      restore_request_headers_on_retry_(retry_policy.restore_request_headers_on_retry()) {
  per_try_timeout_ =
      std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(retry_policy, per_try_timeout, 0));
  per_try_idle_timeout_ =
      std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(retry_policy, per_try_idle_timeout, 0));
  num_retries_ = PROTOBUF_GET_WRAPPED_OR_DEFAULT(retry_policy, num_retries, 1);
  retry_on_ = RetryStateImpl::parseRetryOn(retry_policy.retry_on()).first;
  retry_on_ |= RetryStateImpl::parseRetryGrpcOn(retry_policy.retry_on()).first;
  const auto unknown_tokens = RetryStateImpl::getUnknownRetryOnTokens(retry_policy.retry_on());
  if (!unknown_tokens.empty()) {
    ENVOY_LOG_EVERY_POW_2_MISC(warn,
                               "Unknown retry_on policy token(s) [{}] in retry_on config '{}'. "
                               "These tokens will be silently ignored.",
                               absl::StrJoin(unknown_tokens, ", "), retry_policy.retry_on());
  }

  for (const auto& host_predicate : retry_policy.retry_host_predicate()) {
    auto& factory = Envoy::Config::Utility::getAndCheckFactory<Upstream::RetryHostPredicateFactory>(
        host_predicate);
    auto config = Envoy::Config::Utility::translateToFactoryConfig(host_predicate,
                                                                   validation_visitor, factory);
    retry_host_predicate_configs_.emplace_back(factory, std::move(config));
  }

  const auto& retry_priority = retry_policy.retry_priority();
  if (!retry_priority.name().empty()) {
    auto& factory =
        Envoy::Config::Utility::getAndCheckFactory<Upstream::RetryPriorityFactory>(retry_priority);
    auto config = Envoy::Config::Utility::translateToFactoryConfig(retry_priority,
                                                                   validation_visitor, factory);
    auto factory_cb_or_error = factory.createRetryPriorityFactoryCb(*config, validation_visitor);
    SET_AND_RETURN_IF_NOT_OK(factory_cb_or_error.status(), creation_status);
    retry_priority_factory_cb_ = std::move(*factory_cb_or_error);
  }

  Upstream::RetryExtensionFactoryContextImpl factory_context(common_context.singletonManager());
  for (const auto& options_predicate : retry_policy.retry_options_predicates()) {
    auto& factory =
        Envoy::Config::Utility::getAndCheckFactory<Upstream::RetryOptionsPredicateFactory>(
            options_predicate);
    retry_options_predicates_.emplace_back(
        factory.createOptionsPredicate(*Envoy::Config::Utility::translateToFactoryConfig(
                                           options_predicate, validation_visitor, factory),
                                       factory_context));
  }

  auto host_selection_attempts = retry_policy.host_selection_retry_max_attempts();
  if (host_selection_attempts) {
    host_selection_attempts_ = host_selection_attempts;
  }

  for (auto code : retry_policy.retriable_status_codes()) {
    retriable_status_codes_.emplace_back(code);
  }

  if (retry_policy.has_retry_back_off()) {
    base_interval_ = std::chrono::milliseconds(
        PROTOBUF_GET_MS_REQUIRED(retry_policy.retry_back_off(), base_interval));
    if ((*base_interval_).count() < 1) {
      base_interval_ = std::chrono::milliseconds(1);
    }

    max_interval_ = PROTOBUF_GET_OPTIONAL_MS(retry_policy.retry_back_off(), max_interval);
    if (max_interval_) {
      // Apply the same rounding to max interval in case both are set to sub-millisecond values.
      if ((*max_interval_).count() < 1) {
        max_interval_ = std::chrono::milliseconds(1);
      }

      if ((*max_interval_).count() < (*base_interval_).count()) {
        creation_status = absl::InvalidArgumentError(
            "retry_policy.max_interval must greater than or equal to the base_interval");
        return;
      }
    }
  }

  if (retry_policy.has_rate_limited_retry_back_off()) {
    reset_headers_ = ResetHeaderParserImpl::buildResetHeaderParserVector(
        retry_policy.rate_limited_retry_back_off().reset_headers());

    std::optional<std::chrono::milliseconds> reset_max_interval =
        PROTOBUF_GET_OPTIONAL_MS(retry_policy.rate_limited_retry_back_off(), max_interval);
    if (reset_max_interval.has_value()) {
      std::chrono::milliseconds max_interval = reset_max_interval.value();
      if (max_interval.count() < 1) {
        max_interval = std::chrono::milliseconds(1);
      }
      reset_max_interval_ = max_interval;
    }
  }
}

std::vector<Upstream::RetryHostPredicateSharedPtr> RetryPolicyImpl::retryHostPredicates() const {
  std::vector<Upstream::RetryHostPredicateSharedPtr> predicates;
  predicates.reserve(retry_host_predicate_configs_.size());
  for (const auto& config : retry_host_predicate_configs_) {
    predicates.emplace_back(config.first.createHostPredicate(*config.second, num_retries_));
  }

  return predicates;
}

Upstream::RetryPrioritySharedPtr RetryPolicyImpl::retryPriority() const {
  if (retry_priority_factory_cb_ == nullptr) {
    return nullptr;
  }

  return retry_priority_factory_cb_(num_retries_);
}

RetryStatePtr RetryPolicyImpl::createRetryState(
    Http::RequestHeaderMap& request_headers, const Upstream::ClusterInfo& cluster,
    Server::Configuration::CommonFactoryContext& context, Event::Dispatcher& dispatcher,
    Upstream::ResourcePriority priority, OptRef<StreamInfo::StreamInfo> /*stream_info*/) const {
  return RetryStateImpl::create(*this, request_headers, cluster, context, dispatcher, priority);
}

absl::StatusOr<RetryPolicyConstSharedPtr>
DefaultRetryPolicyFactory::createRetryPolicy(const Protobuf::Message& config,
                                             ProtobufMessage::ValidationVisitor& validation_visitor,
                                             Server::Configuration::CommonFactoryContext& context) {
  return RetryPolicyImpl::create(
      MessageUtil::downcastAndValidate<const envoy::config::route::v3::RetryPolicy&>(
          config, validation_visitor),
      validation_visitor, context);
}

REGISTER_FACTORY(DefaultRetryPolicyFactory, RetryPolicyFactory);

} // namespace Router
} // namespace Envoy
