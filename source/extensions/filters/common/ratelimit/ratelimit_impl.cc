#include "source/extensions/filters/common/ratelimit/ratelimit_impl.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/extensions/common/ratelimit/v3/ratelimit.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/common/assert.h"
#include "source/common/common/macros.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/router/retry_policy_impl.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RateLimit {
namespace {

// Shared zero-retry policy for non-idempotent CONSUME calls. Returning nullptr from
// createRetryState() also blocks header-driven retries (such as x-envoy-retry-on in
// GrpcService.initial_metadata) without constructing a RetryPolicyImpl per call.
class NoRetryPolicy : public Router::RetryPolicyImpl {
public:
  uint32_t numRetries() const override { return 0; }
  Router::RetryStatePtr createRetryState(Http::RequestHeaderMap&, const Upstream::ClusterInfo&,
                                         Server::Configuration::CommonFactoryContext&,
                                         Event::Dispatcher&, Upstream::ResourcePriority,
                                         OptRef<StreamInfo::StreamInfo>) const override {
    return nullptr;
  }
};

const Router::RetryPolicyConstSharedPtr& noRetryPolicy() {
  CONSTRUCT_ON_FIRST_USE(Router::RetryPolicyConstSharedPtr, std::make_shared<NoRetryPolicy>());
}

std::string formatQuotaMode(envoy::service::ratelimit::v3::QuotaMode mode) {
  const std::string& name = envoy::service::ratelimit::v3::QuotaMode_Name(mode);
  return name.empty() ? std::to_string(static_cast<int>(mode)) : name;
}

} // namespace

GrpcClientImpl::GrpcClientImpl(const Grpc::RawAsyncClientSharedPtr& async_client,
                               const std::optional<std::chrono::milliseconds>& timeout)
    : async_client_(async_client), timeout_(timeout),
      service_method_(*Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.ratelimit.v3.RateLimitService.ShouldRateLimit")) {}

GrpcClientImpl::~GrpcClientImpl() { ASSERT(!callbacks_); }

void GrpcClientImpl::cancel() {
  ASSERT(callbacks_ != nullptr);
  if (request_) {
    request_->cancel();
    request_ = nullptr;
  }
  callbacks_ = nullptr;
  requested_quota_mode_ = envoy::service::ratelimit::v3::QuotaMode::DEFAULT;
}

void GrpcClientImpl::detach() {
  if (request_) {
    request_->detach();
    request_ = nullptr;
  }
}

void GrpcClientImpl::createRequest(envoy::service::ratelimit::v3::RateLimitRequest& request,
                                   const std::string& domain,
                                   const std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                                   uint32_t hits_addend,
                                   envoy::service::ratelimit::v3::QuotaMode quota_mode) {
  request.set_domain(domain);
  request.set_hits_addend(hits_addend);
  if (quota_mode != envoy::service::ratelimit::v3::QuotaMode::DEFAULT) {
    request.set_quota_mode(quota_mode);
  }
  for (const Envoy::RateLimit::Descriptor& descriptor : descriptors) {
    ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::filter), trace,
                        "adding ratelimit descriptor: {}", descriptor.toString());
    envoy::extensions::common::ratelimit::v3::RateLimitDescriptor* new_descriptor =
        request.add_descriptors();
    for (const Envoy::RateLimit::DescriptorEntry& entry : descriptor.entries_) {
      envoy::extensions::common::ratelimit::v3::RateLimitDescriptor::Entry* new_entry =
          new_descriptor->add_entries();
      new_entry->set_key(entry.key_);
      new_entry->set_value(entry.value_);
    }
    if (descriptor.limit_) {
      envoy::extensions::common::ratelimit::v3::RateLimitDescriptor_RateLimitOverride* new_limit =
          new_descriptor->mutable_limit();
      new_limit->set_requests_per_unit(descriptor.limit_.value().requests_per_unit_);
      new_limit->set_unit(descriptor.limit_.value().unit_);
      if (descriptor.limit_.value().unit_multiplier_ != 1) {
        new_limit->mutable_unit_multiplier()->set_value(descriptor.limit_.value().unit_multiplier_);
      }
    }
    if (descriptor.hits_addend_.has_value()) {
      new_descriptor->mutable_hits_addend()->set_value(descriptor.hits_addend_.value());
    }
    if (descriptor.is_negative_hits_) {
      new_descriptor->set_is_negative_hits(true);
    }
  }
}

void GrpcClientImpl::limit(RequestCallbacks& callbacks, const std::string& domain,
                           const std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                           Tracing::Span& parent_span, const StreamInfo::StreamInfo& stream_info,
                           uint32_t hits_addend) {
  limit(callbacks, domain, descriptors, parent_span, stream_info, hits_addend,
        envoy::service::ratelimit::v3::QuotaMode::DEFAULT);
}

void GrpcClientImpl::limit(RequestCallbacks& callbacks, const std::string& domain,
                           const std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                           Tracing::Span& parent_span, const StreamInfo::StreamInfo& stream_info,
                           uint32_t hits_addend,
                           envoy::service::ratelimit::v3::QuotaMode quota_mode) {
  // The client should only be used for one outstanding request at a time,
  // so we assert that there is no existing request or callback.
  ASSERT(callbacks_ == nullptr);
  callbacks_ = &callbacks;
  request_ = nullptr;
  requested_quota_mode_ = quota_mode;

  envoy::service::ratelimit::v3::RateLimitRequest request;
  createRequest(request, domain, descriptors, hits_addend, quota_mode);

  auto options = Http::AsyncClient::RequestOptions().setTimeout(timeout_).setParentContext(
      Http::AsyncClient::ParentContext{&stream_info});
  if (quota_mode == envoy::service::ratelimit::v3::QuotaMode::CONSUME) {
    // CONSUME is non-idempotent: override any GrpcService.retry_policy so transport errors or
    // resets cannot automatically replay a usage deduction.
    options.setRetryPolicy(noRetryPolicy());
  }
  auto inflight_request =
      async_client_->send(service_method_, request, *this, parent_span, options);
  if (inflight_request != nullptr) {
    request_ = inflight_request;
  }
}

void GrpcClientImpl::onSuccess(
    Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>&& response,
    Tracing::Span& span) {
  const auto requested_quota_mode = requested_quota_mode_;
  requested_quota_mode_ = envoy::service::ratelimit::v3::QuotaMode::DEFAULT;
  const bool validate_echo =
      requested_quota_mode != envoy::service::ratelimit::v3::QuotaMode::DEFAULT ||
      Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.ratelimit_validate_default_quota_mode_echo");
  if (validate_echo && response->quota_mode() != requested_quota_mode) {
    ENVOY_LOG_EVERY_POW_2_TO_LOGGER(
        Logger::Registry::getLog(Logger::Id::filter), warn,
        "rate limit response quota_mode mismatch: requested={} received={}",
        formatQuotaMode(requested_quota_mode), formatQuotaMode(response->quota_mode()));
    auto call_backs = callbacks_;
    callbacks_ = nullptr;
    request_ = nullptr;
    call_backs->complete(LimitStatus::Error, nullptr, nullptr, nullptr, EMPTY_STRING, nullptr);
    return;
  }

  LimitStatus status = LimitStatus::OK;
  ASSERT(response->overall_code() != envoy::service::ratelimit::v3::RateLimitResponse::UNKNOWN);
  if (response->overall_code() == envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT) {
    status = LimitStatus::OverLimit;
    span.setTag(Constants::get().TraceStatus, Constants::get().TraceOverLimit);
  } else {
    span.setTag(Constants::get().TraceStatus, Constants::get().TraceOk);
  }

  Http::ResponseHeaderMapPtr response_headers_to_add;
  Http::RequestHeaderMapPtr request_headers_to_add;
  if (!response->response_headers_to_add().empty()) {
    response_headers_to_add = Http::ResponseHeaderMapImpl::create();
    for (const auto& h : response->response_headers_to_add()) {
      response_headers_to_add->addCopy(Http::LowerCaseString(h.key()), h.value());
    }
  }

  if (!response->request_headers_to_add().empty()) {
    request_headers_to_add = Http::RequestHeaderMapImpl::create();
    for (const auto& h : response->request_headers_to_add()) {
      request_headers_to_add->addCopy(Http::LowerCaseString(h.key()), h.value());
    }
  }

  DescriptorStatusListPtr descriptor_statuses = std::make_unique<DescriptorStatusList>(
      response->statuses().begin(), response->statuses().end());
  DynamicMetadataPtr dynamic_metadata =
      response->has_dynamic_metadata()
          ? std::make_unique<Protobuf::Struct>(response->dynamic_metadata())
          : nullptr;
  // The rate limit requests applied on stream-done will destroy the client inside the complete
  // callback, so we release the callback here to make the destructor happy.
  auto call_backs = callbacks_;
  callbacks_ = nullptr;
  request_ = nullptr;
  call_backs->complete(status, std::move(descriptor_statuses), std::move(response_headers_to_add),
                       std::move(request_headers_to_add), response->raw_body(),
                       std::move(dynamic_metadata));
}

void GrpcClientImpl::onFailure(Grpc::Status::GrpcStatus status, const std::string& msg,
                               Tracing::Span&) {
  ASSERT(status != Grpc::Status::WellKnownGrpcStatus::Ok);
  ENVOY_LOG_TO_LOGGER(Logger::Registry::getLog(Logger::Id::filter), debug,
                      "rate limit fail, status={} msg={}", status, msg);
  // The rate limit requests applied on stream-done will destroy the client inside the complete
  // callback, so we release the callback here to make the destructor happy.
  auto call_backs = callbacks_;
  callbacks_ = nullptr;
  request_ = nullptr;
  requested_quota_mode_ = envoy::service::ratelimit::v3::QuotaMode::DEFAULT;
  call_backs->complete(LimitStatus::Error, nullptr, nullptr, nullptr, EMPTY_STRING, nullptr);
}

ClientPtr rateLimitClient(Server::Configuration::ServerFactoryContext& context,
                          const Grpc::GrpcServiceConfigWithHashKey& config_with_hash_key,
                          const std::optional<std::chrono::milliseconds>& timeout) {
  // TODO(ramaraochavali): register client to singleton when GrpcClientImpl supports concurrent
  // requests.
  auto client_or_error =
      context.clusterManager().grpcAsyncClientManager().getOrCreateRawAsyncClientWithHashKey(
          config_with_hash_key, context.scope(), true);
  THROW_IF_NOT_OK_REF(client_or_error.status());
  return std::make_unique<Filters::Common::RateLimit::GrpcClientImpl>(client_or_error.value(),
                                                                      timeout);
}

} // namespace RateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
