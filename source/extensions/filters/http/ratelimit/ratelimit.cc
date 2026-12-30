#include "source/extensions/filters/http/ratelimit/ratelimit.h"

#include <algorithm>
#include <string>
#include <vector>

#include "envoy/extensions/common/ratelimit/v3/ratelimit.pb.h"
#include "envoy/http/codes.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/type/v3/ratelimit_unit.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/fmt.h"
#include "source/common/config/utility.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/config_impl.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/extensions/filters/http/ratelimit/ratelimit_headers.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace RateLimitFilter {

namespace {
constexpr absl::string_view HitsAddendFilterStateKey = "envoy.ratelimit.hits_addend";

envoy::service::ratelimit::v3::QuotaMode toRequestQuotaMode(
    envoy::extensions::filters::http::ratelimit::v3::RateLimit::RequestQuotaMode mode) {
  using RequestQuotaMode =
      envoy::extensions::filters::http::ratelimit::v3::RateLimit::RequestQuotaMode;
  switch (mode) {
  case RequestQuotaMode::RateLimit_RequestQuotaMode_CHECK_AND_CONSUME:
    return envoy::service::ratelimit::v3::QuotaMode::CHECK_AND_CONSUME;
  case RequestQuotaMode::RateLimit_RequestQuotaMode_CHECK:
    return envoy::service::ratelimit::v3::QuotaMode::CHECK;
  case RequestQuotaMode::RateLimit_RequestQuotaMode_REQUEST_QUOTA_MODE_DEFAULT:
  default:
    return envoy::service::ratelimit::v3::QuotaMode::DEFAULT;
  }
}

envoy::service::ratelimit::v3::QuotaMode toStreamDoneQuotaMode(
    envoy::extensions::filters::http::ratelimit::v3::RateLimit::StreamDoneQuotaMode mode) {
  using StreamDoneQuotaMode =
      envoy::extensions::filters::http::ratelimit::v3::RateLimit::StreamDoneQuotaMode;
  switch (mode) {
  case StreamDoneQuotaMode::RateLimit_StreamDoneQuotaMode_CONSUME:
    return envoy::service::ratelimit::v3::QuotaMode::CONSUME;
  case StreamDoneQuotaMode::RateLimit_StreamDoneQuotaMode_STREAM_DONE_QUOTA_MODE_DEFAULT:
  default:
    return envoy::service::ratelimit::v3::QuotaMode::DEFAULT;
  }
}

envoy::type::v3::RateLimitUnit
convertRateLimitUnit(envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::Unit unit) {
  using ResponseUnit = envoy::service::ratelimit::v3::RateLimitResponse::RateLimit;
  switch (unit) {
  case ResponseUnit::SECOND:
    return envoy::type::v3::RateLimitUnit::SECOND;
  case ResponseUnit::MINUTE:
    return envoy::type::v3::RateLimitUnit::MINUTE;
  case ResponseUnit::HOUR:
    return envoy::type::v3::RateLimitUnit::HOUR;
  case ResponseUnit::DAY:
    return envoy::type::v3::RateLimitUnit::DAY;
  case ResponseUnit::WEEK:
    return envoy::type::v3::RateLimitUnit::WEEK;
  case ResponseUnit::MONTH:
    return envoy::type::v3::RateLimitUnit::MONTH;
  case ResponseUnit::YEAR:
    return envoy::type::v3::RateLimitUnit::YEAR;
  case ResponseUnit::UNKNOWN:
  default:
    return envoy::type::v3::RateLimitUnit::UNKNOWN;
  }
}

Envoy::RateLimit::DescriptorStatus convertDescriptorStatus(
    const envoy::service::ratelimit::v3::RateLimitResponse::DescriptorStatus& proto_status) {
  Envoy::RateLimit::DescriptorStatus result;
  switch (proto_status.code()) {
  case envoy::service::ratelimit::v3::RateLimitResponse::OK:
    result.code = Envoy::RateLimit::DescriptorStatus::Code::Ok;
    break;
  case envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT:
    result.code = Envoy::RateLimit::DescriptorStatus::Code::OverLimit;
    break;
  case envoy::service::ratelimit::v3::RateLimitResponse::UNKNOWN:
  default:
    result.code = Envoy::RateLimit::DescriptorStatus::Code::Unknown;
    break;
  }
  result.shadow_over_limit = proto_status.shadow_over_limit();
  if (proto_status.has_current_limit()) {
    const auto& limit = proto_status.current_limit();
    Envoy::RateLimit::RateLimitOverride override_limit;
    override_limit.requests_per_unit_ = limit.requests_per_unit();
    override_limit.unit_ = convertRateLimitUnit(limit.unit());
    override_limit.unit_multiplier_ =
        limit.has_unit_multiplier() ? std::max<uint32_t>(limit.unit_multiplier().value(), 1U) : 1;
    result.current_limit = override_limit;
    result.limit_remaining = proto_status.limit_remaining();
  }
  if (proto_status.has_duration_until_reset()) {
    const auto ms_or =
        DurationUtil::durationToMillisecondsNoThrow(proto_status.duration_until_reset());
    if (ms_or.ok()) {
      result.duration_until_reset = std::chrono::milliseconds(ms_or.value());
    }
  }
  return result;
}

void callLimit(Filters::Common::RateLimit::Client& client,
               Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string& domain,
               const std::vector<Envoy::RateLimit::Descriptor>& descriptors,
               Tracing::Span& parent_span, const StreamInfo::StreamInfo& stream_info,
               uint32_t hits_addend, envoy::service::ratelimit::v3::QuotaMode quota_mode) {
  if (quota_mode == envoy::service::ratelimit::v3::QuotaMode::DEFAULT) {
    client.limit(callbacks, domain, descriptors, parent_span, stream_info, hits_addend);
  } else {
    client.limit(callbacks, domain, descriptors, parent_span, stream_info, hits_addend, quota_mode);
  }
}

class HitsAddendObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(HitsAddendFilterStateKey); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    uint32_t hits_addend = 0;
    if (absl::SimpleAtoi(data, &hits_addend)) {
      return std::make_unique<StreamInfo::UInt32AccessorImpl>(hits_addend);
    }
    return nullptr;
  }
};

REGISTER_FACTORY(HitsAddendObjectFactory, StreamInfo::FilterState::ObjectFactory);

} // namespace

struct RcDetailsValues {
  // This request went above the configured limits for the rate limit filter.
  const std::string RateLimited = "request_rate_limited";
  // The rate limiter encountered a failure, and was configured to fail-closed.
  const std::string RateLimitError = "rate_limiter_error";
};
using RcDetails = ConstSingleton<RcDetailsValues>;

FilterConfig::FilterConfig(const envoy::extensions::filters::http::ratelimit::v3::RateLimit& config,
                           const LocalInfo::LocalInfo& local_info, Stats::Scope& scope,
                           Runtime::Loader& runtime,
                           Server::Configuration::ServerFactoryContext& context,
                           absl::Status& creation_status)
    : domain_(config.domain()), stage_(static_cast<uint64_t>(config.stage())),
      request_type_(config.request_type().empty() ? stringToType("both")
                                                  : stringToType(config.request_type())),
      local_info_(local_info), scope_(scope), runtime_(runtime),
      failure_mode_deny_(config.failure_mode_deny()),
      enable_x_ratelimit_headers_(
          config.enable_x_ratelimit_headers() ==
          envoy::extensions::filters::http::ratelimit::v3::RateLimit::DRAFT_VERSION_03),
      rate_limited_status_(toErrorCode(config.rate_limited_status().code())),
      enable_retry_after_header_(config.enable_retry_after_header() &&
                                 rate_limited_status_ == Http::Code::TooManyRequests),
      disable_x_envoy_ratelimited_header_(config.disable_x_envoy_ratelimited_header()),
      rate_limited_grpc_status_(
          config.rate_limited_as_resource_exhausted()
              ? std::make_optional(Grpc::Status::WellKnownGrpcStatus::ResourceExhausted)
              : std::nullopt),
      http_context_(context.httpContext()), stat_names_(scope.symbolTable(), config.stat_prefix()),
      status_on_error_(toRatelimitServerErrorCode(config.status_on_error().code())),
      filter_enabled_(
          config.has_filter_enabled()
              ? std::optional<Envoy::Runtime::FractionalPercent>(
                    Envoy::Runtime::FractionalPercent(config.filter_enabled(), runtime_))
              : std::nullopt),
      filter_enforced_(
          config.has_filter_enforced()
              ? std::optional<Envoy::Runtime::FractionalPercent>(
                    Envoy::Runtime::FractionalPercent(config.filter_enforced(), runtime_))
              : std::nullopt),
      failure_mode_deny_percent_(
          config.has_failure_mode_deny_percent()
              ? std::optional<Envoy::Runtime::FractionalPercent>(
                    Envoy::Runtime::FractionalPercent(config.failure_mode_deny_percent(), runtime_))
              : std::nullopt),
      metadata_namespace_(config.metadata_namespace().empty() ? "envoy.filters.http.ratelimit"
                                                              : config.metadata_namespace()),
      rate_limits_override_option_(config.rate_limits_override_option()),
      request_quota_mode_(toRequestQuotaMode(config.request_quota_mode())),
      stream_done_quota_mode_(toStreamDoneQuotaMode(config.stream_done_quota_mode())) {
  absl::StatusOr<Router::HeaderParserPtr> response_headers_parser_or_ =
      Envoy::Router::HeaderParser::configure(config.response_headers_to_add());
  SET_AND_RETURN_IF_NOT_OK(response_headers_parser_or_.status(), creation_status);
  response_headers_parser_ = std::move(response_headers_parser_or_.value());
  rate_limit_config_ = std::make_unique<Filters::Common::RateLimit::RateLimitConfig>(
      config.rate_limits(), context, creation_status, /*no_limit=*/false);
  if (!creation_status.ok()) {
    return;
  }

  if (config.has_response_consumer()) {
    // Restrict response_consumer to request_quota_mode: CHECK:
    // 1) In DEFAULT/CHECK_AND_CONSUME mode, RLS deducts quota for every eligible descriptor on
    //    the request path, draining unused fallback candidates in fan-out setups (and
    //    double-charging the winning target when paired with apply_on_stream_done).
    // 2) If a consumer turns an OK response into Reject, CHECK_AND_CONSUME has already deducted
    //    quota for a request that Envoy rejects locally without refunding it.
    if (request_quota_mode_ != envoy::service::ratelimit::v3::QuotaMode::CHECK) {
      creation_status =
          absl::InvalidArgumentError("response_consumer requires request_quota_mode to be CHECK");
      return;
    }
    auto* factory = Config::Utility::getFactory<Envoy::RateLimit::ResponseConsumerFactory>(
        config.response_consumer());
    if (factory == nullptr) {
      creation_status = absl::InvalidArgumentError(fmt::format(
          "Didn't find a registered response consumer factory for name: '{}', "
          "type_url: '{}'",
          config.response_consumer().name(), config.response_consumer().typed_config().type_url()));
      return;
    }
    ProtobufTypes::MessagePtr message = factory->createEmptyConfigProto();
    RELEASE_ASSERT(message != nullptr, "");
    RELEASE_ASSERT(message->GetTypeName() != "google.protobuf.Empty", "");
    SET_AND_RETURN_IF_NOT_OK(
        Config::Utility::translateOpaqueConfig(config.response_consumer().typed_config(),
                                               context.messageValidationVisitor(), *message),
        creation_status);
    auto consumer_or = factory->createResponseConsumerFromProto(*message, context);
    SET_AND_RETURN_IF_NOT_OK(consumer_or.status(), creation_status);
    response_consumer_ = std::move(consumer_or.value());
  }
}

void Filter::initiateCall(const Http::RequestHeaderMap& headers) {
  const bool is_internal_request = Http::HeaderUtility::isEnvoyInternalRequest(headers);
  if ((is_internal_request && config_->requestType() == FilterRequestType::External) ||
      (!is_internal_request && config_->requestType() == FilterRequestType::Internal)) {
    return;
  }

  descriptors_.clear();
  // Request-time population: the response has not been produced yet, so no response headers are
  // available to the formatter (%RESP()% resolves empty here, as before).
  populateRateLimitDescriptors(descriptors_, headers, /*response_headers=*/nullptr, false);
  ENVOY_LOG(debug, "rate limit descriptors size: {}", descriptors_.size());
  if (!descriptors_.empty()) {
    state_ = State::Calling;
    initiating_call_ = true;
    callLimit(*client_, *this, getDomain(), descriptors_, callbacks_->activeSpan(),
              callbacks_->streamInfo(), getHitAddend(), config_->requestQuotaMode());
    initiating_call_ = false;
  }
}

void Filter::populateRateLimitDescriptors(std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                                          const Http::RequestHeaderMap& headers,
                                          const Http::ResponseHeaderMap* response_headers,
                                          bool on_stream_done) {
  const bool refresh_route_context = !on_stream_done || route_cache_cleared_;
  if (refresh_route_context) {
    // To use the exact same context for both request and on_stream_done rate limiting descriptors,
    // we save the route and per-route configuration here and use them later. If a
    // response_consumer cleared the route cache, refresh on stream-done so the selected route is
    // charged instead of the original route.
    route_ = callbacks_->routeSharedPtr();
    cluster_ = callbacks_->clusterInfoSharedPtr();
  }
  if (!route_ || !cluster_) {
    return;
  }
  const Router::RouteEntry* route_entry = route_->routeEntry();
  if (!route_entry) {
    return;
  }
  if (refresh_route_context) {
    initializeRouteConfigs();
    initializeVirtualHostRateLimitOption(route_entry);
  }

  const bool all_levels = override_option_ == envoy::extensions::common::ratelimit::v3::ALL_LEVELS;

  // The embedded rate limits in the typed_per_filter_config take precedence over the filter level
  // and the route rate limits. Only the most specific one is used unless all levels are applied.
  bool populated = false;
  for (const FilterConfigPerRoute& route_config :
       absl::MakeConstSpan(route_configs_).subspan(0, all_levels ? route_configs_.size() : 1)) {
    if (route_config.hasRateLimitConfigs()) {
      route_config.populateDescriptors(headers, response_headers, callbacks_->streamInfo(),
                                       descriptors, on_stream_done);
      populated = true;
    }
  }

  // The filter level embedded rate limits take precedence over the route rate limits.
  if ((!populated || all_levels) && config_->hasRateLimitConfigs()) {
    config_->populateDescriptors(headers, response_headers, callbacks_->streamInfo(), descriptors,
                                 on_stream_done);
    populated = true;
  }
  if (populated) {
    return;
  }

  // Get all applicable rate limit policy entries for the route.
  populateRateLimitDescriptorsForPolicy(route_entry->rateLimitPolicy(), descriptors, headers,
                                        on_stream_done);

  switch (vh_rate_limits_) {
  case VhRateLimitOptions::Ignore:
    break;
  case VhRateLimitOptions::Include:
    populateRateLimitDescriptorsForPolicy(route_->virtualHost().rateLimitPolicy(), descriptors,
                                          headers, on_stream_done);
    break;
  case VhRateLimitOptions::Override:
    if (route_entry->rateLimitPolicy().empty()) {
      populateRateLimitDescriptorsForPolicy(route_->virtualHost().rateLimitPolicy(), descriptors,
                                            headers, on_stream_done);
    }
  }
}

double Filter::getHitAddend() {
  const StreamInfo::UInt32Accessor* hits_addend_filter_state =
      callbacks_->streamInfo().filterState()->getDataReadOnly<StreamInfo::UInt32Accessor>(
          HitsAddendFilterStateKey);
  double hits_addend = 0;
  if (hits_addend_filter_state != nullptr) {
    hits_addend = hits_addend_filter_state->value();
  }
  return hits_addend;
}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool) {
  request_headers_ = &headers;
  if (!config_->enabled()) {
    return Http::FilterHeadersStatus::Continue;
  }

  initiateCall(headers);
  return (state_ == State::Calling || state_ == State::Responded)
             ? Http::FilterHeadersStatus::StopIteration
             : Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus Filter::decodeData(Buffer::Instance&, bool) {
  ASSERT(state_ != State::Responded);
  if (state_ != State::Calling) {
    return Http::FilterDataStatus::Continue;
  }
  // If the request is too large, stop reading new data until the buffer drains.
  return Http::FilterDataStatus::StopIterationAndWatermark;
}

Http::FilterTrailersStatus Filter::decodeTrailers(Http::RequestTrailerMap&) {
  ASSERT(state_ != State::Responded);
  return state_ == State::Calling ? Http::FilterTrailersStatus::StopIteration
                                  : Http::FilterTrailersStatus::Continue;
}

void Filter::setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) {
  callbacks_ = &callbacks;
}

Http::Filter1xxHeadersStatus Filter::encode1xxHeaders(Http::ResponseHeaderMap&) {
  return Http::Filter1xxHeadersStatus::Continue;
}

Http::FilterHeadersStatus Filter::encodeHeaders(Http::ResponseHeaderMap& headers, bool) {
  // Capture the response headers so a stream-done (apply_on_stream_done) descriptor can resolve
  // %RESP()% in hits_addend.format. Safe as a raw pointer: the response header map is owned by the
  // ActiveStream and outlives filter destruction (onDestroy), just like request_headers_.
  response_headers_ = &headers;
  populateResponseHeaders(headers, /*from_local_reply=*/false);
  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus Filter::encodeData(Buffer::Instance&, bool) {
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus Filter::encodeTrailers(Http::ResponseTrailerMap&) {
  return Http::FilterTrailersStatus::Continue;
}

Http::FilterMetadataStatus Filter::encodeMetadata(Http::MetadataMap&) {
  return Http::FilterMetadataStatus::Continue;
}

void Filter::setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks&) {}

void Filter::onDestroy() {
  if (state_ == State::Calling) {
    state_ = State::Complete;
    client_->cancel();
  } else if (client_ != nullptr && request_headers_ != nullptr) {
    // Skip unconditional CONSUME when this filter itself rejected the request locally.
    if (state_ == State::Responded &&
        config_->streamDoneQuotaMode() == envoy::service::ratelimit::v3::QuotaMode::CONSUME) {
      return;
    }
    std::vector<Envoy::RateLimit::Descriptor> descriptors;
    populateRateLimitDescriptors(descriptors, *request_headers_, response_headers_, true);
    if (!descriptors.empty()) {
      // If the limit() call fails directly then the callback and client will be destroyed
      // when calling the limit() function. To make sure we can call the detach() function
      // safely, we convert the client_ to a shared_ptr.

      std::shared_ptr<Filters::Common::RateLimit::Client> shared_client = std::move(client_);
      // Since this filter is being destroyed, we need to keep the client alive until the request
      // is complete by leaking the client with OnStreamDoneCallBack.
      std::shared_ptr<OnStreamDoneCallBack> callback =
          std::make_shared<OnStreamDoneCallBack>(shared_client, cluster_, config_);
      callback->keepAlive();
      callLimit(callback->client(), *callback, getDomain(), descriptors,
                Tracing::NullSpan::instance(), callbacks_->streamInfo(), getHitAddend(),
                config_->streamDoneQuotaMode());
      // If the limit() call fails directly then the detach() will be no-op.
      shared_client->detach();
    }
  }
}

void Filter::complete(Filters::Common::RateLimit::LimitStatus status,
                      Filters::Common::RateLimit::DescriptorStatusListPtr&& descriptor_statuses,
                      Http::ResponseHeaderMapPtr&& response_headers_to_add,
                      Http::RequestHeaderMapPtr&& request_headers_to_add,
                      const std::string& response_body,
                      Filters::Common::RateLimit::DynamicMetadataPtr&& dynamic_metadata) {
  state_ = State::Complete;
  response_headers_to_add_ = std::move(response_headers_to_add);
  Http::HeaderMapPtr req_headers_to_add = std::move(request_headers_to_add);
  Stats::StatName empty_stat_name;
  Filters::Common::RateLimit::StatNames& stat_names = config_->statNames();

  if (dynamic_metadata != nullptr && !dynamic_metadata->fields().empty()) {
    callbacks_->streamInfo().setDynamicMetadata(config_->metadataNamespace(), *dynamic_metadata);
  }

  // Sample filter_enforced at most once per request so consumer gating and 429 enforcement always
  // see the same decision when filter_enforced is fractional.
  std::optional<bool> enforced_decision;
  auto is_enforced = [&]() {
    if (!enforced_decision.has_value()) {
      enforced_decision = config_->enforced();
    }
    return *enforced_decision;
  };

  bool clear_route_cache = false;
  bool skip_x_ratelimit_headers = false;
  const Envoy::RateLimit::ResponseConsumer* response_consumer = config_->responseConsumer();
  if (response_consumer != nullptr && request_headers_ != nullptr && !descriptors_.empty() &&
      is_enforced()) {
    // Apply backend request headers before invoking the consumer (matching the ResponseConsumer
    // contract).
    appendRequestHeaders(req_headers_to_add);

    Envoy::RateLimit::OverallStatus overall_status = Envoy::RateLimit::OverallStatus::Ok;
    if (status == Filters::Common::RateLimit::LimitStatus::OverLimit) {
      overall_status = Envoy::RateLimit::OverallStatus::OverLimit;
    } else if (status == Filters::Common::RateLimit::LimitStatus::Error) {
      overall_status = Envoy::RateLimit::OverallStatus::Error;
    }

    absl::InlinedVector<Envoy::RateLimit::DescriptorStatus, 8> converted_statuses;
    if (status != Filters::Common::RateLimit::LimitStatus::Error &&
        descriptor_statuses != nullptr) {
      if (descriptor_statuses->size() == descriptors_.size()) {
        converted_statuses.reserve(descriptor_statuses->size());
        for (const auto& proto_status : *descriptor_statuses) {
          converted_statuses.push_back(convertDescriptorStatus(proto_status));
        }
      } else if (!descriptor_statuses->empty()) {
        ENVOY_LOG_EVERY_POW_2(
            warn,
            "rate limit response descriptor status count ({}) does not match descriptor count "
            "({}); passing empty statuses to response_consumer",
            descriptor_statuses->size(), descriptors_.size());
      } else {
        ENVOY_LOG(debug,
                  "rate limit response descriptor status count ({}) does not match descriptor "
                  "count ({}); passing empty statuses to response_consumer",
                  descriptor_statuses->size(), descriptors_.size());
      }
    }

    const Envoy::RateLimit::ResponseConsumerResult consumer_result =
        response_consumer->consume(overall_status, descriptors_, converted_statuses,
                                   *request_headers_, callbacks_->streamInfo());
    clear_route_cache = consumer_result.clear_route_cache;

    // On Error, always record error and obey failure_mode_deny / failure_mode_deny_percent so a
    // consumer cannot hide an RLS outage or bypass quota_mode echo validation.
    if (status != Filters::Common::RateLimit::LimitStatus::Error) {
      switch (consumer_result.decision) {
      case Envoy::RateLimit::ResponseDecision::Default:
        break;
      case Envoy::RateLimit::ResponseDecision::Allow:
        if (status == Filters::Common::RateLimit::LimitStatus::OverLimit) {
          cluster_->statsScope().counterFromStatName(stat_names.over_limit_overridden_).inc();
          // Suppress X-RateLimit-* headers (which reflect the minimum remaining candidate, e.g. 0
          // from a skipped target) and any RLS over-limit response headers.
          skip_x_ratelimit_headers = true;
          response_headers_to_add_.reset();
          status = Filters::Common::RateLimit::LimitStatus::OK;
        }
        break;
      case Envoy::RateLimit::ResponseDecision::Reject:
        if (status == Filters::Common::RateLimit::LimitStatus::OK) {
          // Raw evaluation was under limit, so suppress both generated and backend-supplied
          // X-RateLimit-* and Retry-After headers while preserving unrelated response headers.
          skip_x_ratelimit_headers = true;
          if (response_headers_to_add_ != nullptr) {
            removeRateLimitHeaders(*response_headers_to_add_);
          }
        }
        status = Filters::Common::RateLimit::LimitStatus::OverLimit;
        break;
      }
    }
  }

  if (descriptor_statuses != nullptr &&
      std::any_of(
          descriptor_statuses->begin(), descriptor_statuses->end(),
          [](const auto& descriptor_status) { return descriptor_status.shadow_over_limit(); })) {
    cluster_->statsScope().counterFromStatName(stat_names.shadow_over_limit_).inc();
  }

  switch (status) {
  case Filters::Common::RateLimit::LimitStatus::OK:
    cluster_->statsScope().counterFromStatName(stat_names.ok_).inc();
    break;
  case Filters::Common::RateLimit::LimitStatus::Error:
    ENVOY_LOG(debug, "rate limit status, status={}", static_cast<int>(status));
    cluster_->statsScope().counterFromStatName(stat_names.error_).inc();
    break;
  case Filters::Common::RateLimit::LimitStatus::OverLimit:
    cluster_->statsScope().counterFromStatName(stat_names.over_limit_).inc();
    Http::CodeStats::ResponseStatInfo info{config_->scope(),
                                           cluster_->statsScope(),
                                           empty_stat_name,
                                           enumToInt(config_->rateLimitedStatus()),
                                           true,
                                           empty_stat_name,
                                           empty_stat_name,
                                           empty_stat_name,
                                           empty_stat_name,
                                           empty_stat_name,
                                           false};
    httpContext().codeStats().chargeResponseStat(info, false);
    if (config_->enableXEnvoyRateLimitedHeader()) {
      if (response_headers_to_add_ == nullptr) {
        response_headers_to_add_ = Http::ResponseHeaderMapImpl::create();
      }
      response_headers_to_add_->setReferenceEnvoyRateLimited(
          Http::Headers::get().EnvoyRateLimitedValues.True);
    }
    break;
  }

  if (!skip_x_ratelimit_headers && descriptor_statuses != nullptr &&
      !descriptor_statuses->empty()) {
    if (response_headers_to_add_ == nullptr) {
      response_headers_to_add_ = Http::ResponseHeaderMapImpl::create();
    }
    XRateLimitHeaderUtils::populateHeaders(descriptors_, config_->enableXRateLimitHeaders(),
                                           *descriptor_statuses, *response_headers_to_add_);
  }

  auto clear_route_cache_if_needed = [&]() {
    if (clear_route_cache) {
      if (auto downstream_cb = callbacks_->downstreamCallbacks(); downstream_cb.has_value()) {
        downstream_cb->clearRouteCache();
        route_cache_cleared_ = true;
      }
    }
  };

  if (status == Filters::Common::RateLimit::LimitStatus::OverLimit && is_enforced()) {
    if (!skip_x_ratelimit_headers && descriptor_statuses != nullptr &&
        !descriptor_statuses->empty()) {
      if (response_headers_to_add_ == nullptr) {
        response_headers_to_add_ = Http::ResponseHeaderMapImpl::create();
      }
      populateRetryAfterHeader(*descriptor_statuses, *response_headers_to_add_,
                               config_->enableRetryAfterHeader());
    }
    state_ = State::Responded;
    callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited);
    callbacks_->sendLocalReply(
        config_->rateLimitedStatus(), response_body,
        [this](Http::HeaderMap& headers) {
          populateResponseHeaders(headers, /*from_local_reply=*/true);
          config_->responseHeadersParser().evaluateHeaders(
              headers, {request_headers_, dynamic_cast<const Http::ResponseHeaderMap*>(&headers)},
              callbacks_->streamInfo());
        },
        config_->rateLimitedGrpcStatus(), RcDetails::get().RateLimited);
  } else if (status == Filters::Common::RateLimit::LimitStatus::Error) {
    if (config_->failureModeAllow()) {
      cluster_->statsScope().counterFromStatName(stat_names.failure_mode_allowed_).inc();
      clear_route_cache_if_needed();
      if (!initiating_call_) {
        appendRequestHeaders(req_headers_to_add);
        callbacks_->continueDecoding();
      }
    } else {
      state_ = State::Responded;
      callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError);
      callbacks_->sendLocalReply(config_->statusOnError(), response_body, nullptr, std::nullopt,
                                 RcDetails::get().RateLimitError);
    }
  } else {
    clear_route_cache_if_needed();
    if (!initiating_call_) {
      appendRequestHeaders(req_headers_to_add);
      callbacks_->continueDecoding();
    }
  }
}

void Filter::populateRateLimitDescriptorsForPolicy(const Router::RateLimitPolicy& rate_limit_policy,
                                                   std::vector<RateLimit::Descriptor>& descriptors,
                                                   const Http::RequestHeaderMap& headers,
                                                   bool on_stream_done) {
  for (const Router::RateLimitPolicyEntry& rate_limit :
       rate_limit_policy.getApplicableRateLimit(config_->stage())) {
    const std::string& disable_key = rate_limit.disableKey();
    if (!disable_key.empty() &&
        !config_->runtime().snapshot().featureEnabled(
            fmt::format("ratelimit.{}.http_filter_enabled", disable_key), 100)) {
      continue;
    }
    const bool apply_on_stream_done = rate_limit.applyOnStreamDone();
    if (on_stream_done == apply_on_stream_done) {
      rate_limit.populateDescriptors(descriptors, config_->localInfo().clusterName(), headers,
                                     callbacks_->streamInfo());
    }
  }
}

void Filter::populateResponseHeaders(Http::HeaderMap& response_headers, bool from_local_reply) {
  if (response_headers_to_add_) {
    // If the ratelimit service is sending back the content-type header and we're
    // populating response headers for a local reply, overwrite the existing
    // content-type header.
    //
    // We do this because sendLocalReply initially sets content-type to text/plain
    // whenever the response body is non-empty, but we want the content-type coming
    // from the ratelimit service to be authoritative in this case.
    if (from_local_reply && !response_headers_to_add_->getContentTypeValue().empty()) {
      response_headers.remove(Http::Headers::get().ContentType);
    }
    Http::HeaderMapImpl::copyFrom(response_headers, *response_headers_to_add_);
    response_headers_to_add_ = nullptr;
  }
}

void Filter::appendRequestHeaders(Http::HeaderMapPtr& request_headers_to_add) {
  if (request_headers_to_add && request_headers_) {
    Http::HeaderMapImpl::copyFrom(*request_headers_, *request_headers_to_add);
    request_headers_to_add = nullptr;
  }
}

void Filter::initializeVirtualHostRateLimitOption(const Router::RouteEntry* route_entry) {
  if (route_entry->includeVirtualHostRateLimits()) {
    vh_rate_limits_ = VhRateLimitOptions::Include;
  } else {
    if (!route_configs_.empty()) {
      switch (route_configs_[0].get().virtualHostRateLimits()) {
      case envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::INCLUDE:
        vh_rate_limits_ = VhRateLimitOptions::Include;
        break;
      case envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::IGNORE:
        vh_rate_limits_ = VhRateLimitOptions::Ignore;
        break;
      case envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::OVERRIDE:
      default:
        vh_rate_limits_ = VhRateLimitOptions::Override;
      }
    } else {
      vh_rate_limits_ = VhRateLimitOptions::Override;
    }
  }
}

void Filter::initializeRouteConfigs() {
  route_configs_.clear();
  // In ascending order of specificity. Reverse it to put the most specific one first.
  const auto all_configs = Http::Utility::getAllPerFilterConfig<FilterConfigPerRoute>(callbacks_);
  for (auto it = all_configs.rbegin(); it != all_configs.rend(); ++it) {
    route_configs_.push_back(*it);
  }

  // The most specific set option wins and the filter level config is the least specific one.
  override_option_ = config_->rateLimitsOverrideOption();
  for (const FilterConfigPerRoute& route_config : route_configs_) {
    if (route_config.rateLimitsOverrideOption() !=
        envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED) {
      override_option_ = route_config.rateLimitsOverrideOption();
      break;
    }
  }
}

std::string Filter::getDomain() {
  if (!route_configs_.empty() && !route_configs_[0].get().domain().empty()) {
    return route_configs_[0].get().domain();
  }
  return config_->domain();
}

void OnStreamDoneCallBack::complete(Filters::Common::RateLimit::LimitStatus status,
                                    Filters::Common::RateLimit::DescriptorStatusListPtr&&,
                                    Http::ResponseHeaderMapPtr&&, Http::RequestHeaderMapPtr&&,
                                    const std::string&,
                                    Filters::Common::RateLimit::DynamicMetadataPtr&&) {
  if (status == Filters::Common::RateLimit::LimitStatus::Error && cluster_ != nullptr) {
    cluster_->statsScope().counterFromStatName(config_->statNames().stream_done_error_).inc();
  }
  self_.reset();
}

bool FilterConfig::enabled() const {
  if (filter_enabled_.has_value()) {
    return filter_enabled_->enabled();
  }
  return runtime_.snapshot().featureEnabled("ratelimit.http_filter_enabled", 100);
}

bool FilterConfig::enforced() const {
  if (filter_enforced_.has_value()) {
    return filter_enforced_->enabled();
  }
  return runtime_.snapshot().featureEnabled("ratelimit.http_filter_enforcing", 100);
}

} // namespace RateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
