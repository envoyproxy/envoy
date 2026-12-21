#include "source/extensions/filters/http/local_ratelimit/local_ratelimit.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/common/ratelimit/v3/ratelimit.pb.h"
#include "envoy/extensions/filters/http/local_ratelimit/v3/local_rate_limit.pb.h"
#include "envoy/http/codes.h"

#include "source/common/config/utility.h"
#include "source/common/config/well_known_names.h"
#include "source/common/http/utility.h"
#include "source/common/router/config_impl.h"
#include "source/common/stats/utility.h"
#include "source/extensions/filters/http/common/ratelimit_headers.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace LocalRateLimitFilter {
namespace {

Filters::Common::LocalRateLimit::LocalRateLimiter::Result
evaluateLimiterDescriptors(Filters::Common::LocalRateLimit::LocalRateLimiterImpl& limiter,
                           bool is_peek,
                           absl::Span<const RateLimit::Descriptor> request_descriptors,
                           std::vector<RateLimit::DescriptorStatus>* statuses) {
  if (is_peek) {
    return limiter.peekDescriptors(request_descriptors, statuses);
  }
  ASSERT(statuses == nullptr);
  return limiter.requestAllowed(request_descriptors);
}

} // namespace

const std::string& PerConnectionRateLimiter::key() {
  CONSTRUCT_ON_FIRST_USE(std::string, "per_connection_local_rate_limiter");
}

FilterConfig::FilterConfig(
    const envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit& config,
    Server::Configuration::CommonFactoryContext& context, Stats::Scope& scope,
    absl::Status& creation_status, const bool per_route)
    : dispatcher_(context.mainThreadDispatcher()), status_(toErrorCode(config.status().code())),
      stats_(generateStats(config.stat_prefix(), scope)),
      fill_interval_(std::chrono::milliseconds(
          PROTOBUF_GET_MS_OR_DEFAULT(config.token_bucket(), fill_interval, 0))),
      max_tokens_(config.token_bucket().max_tokens()),
      tokens_per_fill_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config.token_bucket(), tokens_per_fill, 1)),
      max_dynamic_descriptors_(
          config.has_max_dynamic_descriptors() ? config.max_dynamic_descriptors().value() : 20),
      descriptors_(config.descriptors()),
      rate_limit_per_connection_(config.local_rate_limit_per_downstream_connection()),
      always_consume_default_token_bucket_(
          config.has_always_consume_default_token_bucket()
              ? config.always_consume_default_token_bucket().value()
              : true),

      local_info_(context.localInfo()), runtime_(context.runtime()),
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
      stage_(static_cast<uint64_t>(config.stage())),
      has_descriptors_(!config.descriptors().empty()),
      has_stream_done_actions_(
          std::any_of(config.rate_limits().begin(), config.rate_limits().end(),
                      [](const auto& rate_limit) { return rate_limit.apply_on_stream_done(); })),
      enable_x_rate_limit_headers_(config.enable_x_ratelimit_headers() ==
                                   envoy::extensions::common::ratelimit::v3::DRAFT_VERSION_03),
      enable_retry_after_header_(config.enable_retry_after_header() &&
                                 status_ == Http::Code::TooManyRequests),
      vh_rate_limits_(config.vh_rate_limits()),
      rate_limits_override_option_(config.rate_limits_override_option()),
      request_mode_(config.request_mode()),
      rate_limited_grpc_status_(
          config.rate_limited_as_resource_exhausted()
              ? std::make_optional(Grpc::Status::WellKnownGrpcStatus::ResourceExhausted)
              : std::nullopt) {
  auto response_headers_parser_or =
      Envoy::Router::HeaderParser::configure(config.response_headers_to_add());
  SET_AND_RETURN_IF_NOT_OK(response_headers_parser_or.status(), creation_status);
  response_headers_parser_ = std::move(response_headers_parser_or.value());

  auto request_headers_parser_or =
      Envoy::Router::HeaderParser::configure(config.request_headers_to_add_when_not_enforced());
  SET_AND_RETURN_IF_NOT_OK(request_headers_parser_or.status(), creation_status);
  request_headers_parser_ = std::move(request_headers_parser_or.value());

  const bool is_peek = isPeekMode();

  // Note: no token bucket is fine for the global config, which would be the case for enabling
  //       the filter globally but disabled and then applying limits at the virtual host or
  //       route level. At the virtual or route level, CONSUME mode requires a token bucket,
  //       while PEEK mode ignores the default token bucket and may omit it.
  if (per_route && !is_peek && !config.has_token_bucket()) {
    creation_status = absl::InvalidArgumentError(
        "local rate limit token bucket must be set for per filter configs");
    return;
  }

  // TODO(wbpcode): support the per connection rate limiting with the rate limits override option
  // after the per connection limiter is fixed to be keyed by the config that creates it.
  if (rate_limit_per_connection_ &&
      rate_limits_override_option_ !=
          envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED) {
    creation_status =
        absl::InvalidArgumentError("rate_limits_override_option is set and "
                                   "local_rate_limit_per_downstream_connection is set to true");
    return;
  }

  rate_limit_config_ = std::make_unique<Filters::Common::RateLimit::RateLimitConfig>(
      config.rate_limits(), context, creation_status);
  if (!creation_status.ok()) {
    return;
  }

  if (config.has_response_consumer()) {
    if (!is_peek) {
      creation_status =
          absl::InvalidArgumentError("response_consumer requires request_mode to be set to PEEK");
      return;
    }
    auto* factory = Envoy::Config::Utility::getFactory<Envoy::RateLimit::ResponseConsumerFactory>(
        config.response_consumer());
    if (factory == nullptr) {
      creation_status = absl::InvalidArgumentError(fmt::format(
          "Didn't find a registered response_consumer implementation for name: '{}', type_url: "
          "'{}'",
          config.response_consumer().name(), config.response_consumer().typed_config().type_url()));
      return;
    }
    ProtobufTypes::MessagePtr message = factory->createEmptyConfigProto();
    RELEASE_ASSERT(message != nullptr, "");
    RELEASE_ASSERT(message->GetTypeName() != "google.protobuf.Empty", "");
    SET_AND_RETURN_IF_NOT_OK(
        Envoy::Config::Utility::translateOpaqueConfig(config.response_consumer().typed_config(),
                                                      context.messageValidationVisitor(), *message),
        creation_status);
    auto consumer_or = factory->createResponseConsumerFromProto(*message, context);
    SET_AND_RETURN_IF_NOT_OK(consumer_or.status(), creation_status);
    response_consumer_ = std::move(consumer_or.value());
  }

  if (is_peek) {
    if (!has_descriptors_) {
      ENVOY_LOG_FIRST_N(
          warn, 20,
          "'request_mode: PEEK' is set without 'descriptors'; PEEK ignores the default token "
          "bucket and will allow all requests.");
    }
    const bool has_request_actions =
        std::any_of(config.rate_limits().begin(), config.rate_limits().end(),
                    [](const auto& rate_limit) { return !rate_limit.apply_on_stream_done(); });
    if (has_stream_done_actions_ && !has_request_actions) {
      ENVOY_LOG_FIRST_N(
          warn, 20,
          "'request_mode: PEEK' has 'apply_on_stream_done' rules but no request-path rules in "
          "'rate_limits'; request-path evaluation will generate no descriptors.");
    } else if (!has_stream_done_actions_) {
      ENVOY_LOG_FIRST_N(
          warn, 20,
          "'request_mode: PEEK' is set without any 'apply_on_stream_done' rules in 'rate_limits'; "
          "peeked buckets will not be deducted by this filter.");
    }
  }

  if (rate_limit_config_->empty()) {
    if (!config.descriptors().empty()) {
      ENVOY_LOG_FIRST_N(
          warn, 20,
          "'descriptors' is set but only used by route configuration. Please configure the local "
          "rate limit filter using the embedded 'rate_limits' field as route configuration for "
          "local rate limits will be ignored in the future.");
    }
  }

  Filters::Common::LocalRateLimit::ShareProviderSharedPtr share_provider;
  if (config.has_local_cluster_rate_limit()) {
    if (rate_limit_per_connection_) {
      creation_status =
          absl::InvalidArgumentError("local_cluster_rate_limit is set and "
                                     "local_rate_limit_per_downstream_connection is set to true");
      return;
    }
    if (!context.clusterManager().localClusterName().has_value()) {
      creation_status = absl::InvalidArgumentError(
          "local_cluster_rate_limit is set but no local cluster name is present");
      return;
    }

    // If the local cluster name is set then the relevant cluster must exist or the cluster
    // manager will fail to initialize.
    share_provider_manager_ = Filters::Common::LocalRateLimit::ShareProviderManager::singleton(
        dispatcher_, context.clusterManager(), context.singletonManager());
    if (!share_provider_manager_) {
      creation_status = absl::InvalidArgumentError(
          "local_cluster_rate_limit is set but no local cluster is present");
      return;
    }

    share_provider = share_provider_manager_->getShareProvider(config.local_cluster_rate_limit());
  }

  rate_limiter_ = std::make_unique<Filters::Common::LocalRateLimit::LocalRateLimiterImpl>(
      fill_interval_, max_tokens_, tokens_per_fill_, dispatcher_, descriptors_,
      always_consume_default_token_bucket_, std::move(share_provider), max_dynamic_descriptors_);
}

Filters::Common::LocalRateLimit::LocalRateLimiter::Result
FilterConfig::requestAllowed(absl::Span<const RateLimit::Descriptor> request_descriptors) const {
  return rate_limiter_->requestAllowed(request_descriptors);
}

Filters::Common::LocalRateLimit::LocalRateLimiter::Result
FilterConfig::evaluateDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                                  std::vector<RateLimit::DescriptorStatus>* statuses) const {
  return evaluateLimiterDescriptors(*rate_limiter_, isPeekMode(), request_descriptors, statuses);
}

LocalRateLimitStats FilterConfig::generateStats(const std::string& prefix, Stats::Scope& scope) {
  // (<stat_prefix>.)http_local_rate_limit.<stat>: the stats are named after the filter's own stat
  // prefix rather than the one of the filter chain, and that prefix is their tag.
  const Stats::TagStringView tag{Envoy::Config::TagNames::get().LOCAL_HTTP_RATELIMIT_PREFIX,
                                 prefix};
  Stats::LiteScopeHelper helper(scope, "http_local_rate_limit",
                                prefix.empty() ? Stats::TagStringViewSpan()
                                               : Stats::TagStringViewSpan{tag},
                                absl::StrCat(prefix, ".http_local_rate_limit"),
                                /*sanitize=*/false);
  return {ALL_LOCAL_RATE_LIMIT_STATS(POOL_COUNTER(helper))};
}

bool FilterConfig::enabled() const {
  return filter_enabled_.has_value() ? filter_enabled_->enabled() : false;
}

bool FilterConfig::enforced() const {
  return filter_enforced_.has_value() ? filter_enforced_->enabled() : false;
}

Filter::Filter(FilterConfigSharedPtr config) : config_(std::move(config)), used_config_(*config_) {}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool) {
  // We can never assume that the configuration/route will not change between
  // decodeHeaders() and encodeHeaders().
  // Store the configurations because we will use them later in encodeHeaders().
  route_cache_cleared_ = false;
  locally_rejected_ = false;
  initializeUsedConfigs();

  rate_limit_enabled_ = used_config_->enabled();
  if (!rate_limit_enabled_) {
    return Http::FilterHeadersStatus::Continue;
  }

  used_config_->stats().enabled_.inc();

  const RateLimit::ResponseConsumer* response_consumer = used_config_->responseConsumer();
  const bool has_override_option =
      override_option_ !=
      envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED;
  std::vector<RateLimit::Descriptor> descriptors;
  std::vector<RateLimit::DescriptorStatus> statuses;

  Filters::Common::LocalRateLimit::LocalRateLimiter::Result result;
  if (has_override_option) {
    // The legacy rate limits of the route and virtual host are ignored completely.
    if (response_consumer != nullptr) {
      // Evaluate PEEK levels first so CONSUME levels never lose tokens when the request is
      // rejected by the PEEK + response_consumer phase.
      result = evaluatePeekConfigs(headers, descriptors, statuses);
    } else {
      result = evaluateByConfigs(headers).value();
    }
  } else {
    if (used_config_->hasDescriptors()) {
      if (used_config_->hasRateLimitConfigs()) {
        used_config_->populateDescriptors(headers, /*response_headers=*/nullptr,
                                          decoder_callbacks_->streamInfo(), descriptors,
                                          /*on_stream_done=*/false);
      } else {
        populateDescriptors(descriptors, headers);
      }
    }

    logPopulatedDescriptors(descriptors);

    result = evaluateDescriptors(descriptors, response_consumer != nullptr ? &statuses : nullptr);
  }

  // Sample filter_enforced at most once per request so consumer gating, route-cache clearing, and
  // local-reply enforcement always see the same decision when filter_enforced is fractional.
  std::optional<bool> enforced_decision;
  auto is_enforced = [&]() {
    if (!enforced_decision.has_value()) {
      enforced_decision = used_config_->enforced();
    }
    return *enforced_decision;
  };

  bool forced_reject = false;
  bool clear_route_cache = false;
  if (response_consumer != nullptr && !descriptors.empty() && is_enforced()) {
    ASSERT(statuses.size() == descriptors.size());
    const bool shadow_only_rejection = !result.allowed && result.token_bucket_context != nullptr &&
                                       result.token_bucket_context->shadowMode();
    const bool raw_enforced_over_limit = !result.allowed && !shadow_only_rejection;
    const RateLimit::OverallStatus overall_status = raw_enforced_over_limit
                                                        ? RateLimit::OverallStatus::OverLimit
                                                        : RateLimit::OverallStatus::Ok;

    const RateLimit::ResponseConsumerResult consumer_result = response_consumer->consume(
        overall_status, descriptors, statuses, headers, decoder_callbacks_->streamInfo());
    clear_route_cache = consumer_result.clear_route_cache;

    switch (consumer_result.decision) {
    case RateLimit::ResponseDecision::Default:
      break;
    case RateLimit::ResponseDecision::Allow:
      if (raw_enforced_over_limit) {
        used_config_->stats().over_limit_overridden_.inc();
      }
      if (!result.allowed) {
        result.allowed = true;
        result.token_bucket_context = nullptr;
        result.x_ratelimit_option =
            RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED;
      }
      break;
    case RateLimit::ResponseDecision::Reject:
      if (!raw_enforced_over_limit) {
        result.allowed = false;
        forced_reject = true;
        // Raw evaluation was not over an enforced limit, so suppress bucket headers (including any
        // unrelated exhausted shadow-mode bucket) to match global ratelimit.
        result.token_bucket_context = nullptr;
        result.x_ratelimit_option =
            RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED;
      }
      break;
    }
  }

  const bool peek_enforced_reject =
      !result.allowed && (forced_reject || result.token_bucket_context == nullptr ||
                          !result.token_bucket_context->shadowMode());
  if (has_override_option && response_consumer != nullptr && !peek_enforced_reject) {
    if (auto consume_result = evaluateByConfigs(headers, /*skip_peek=*/true);
        consume_result.has_value()) {
      const bool consume_shadow = consume_result->token_bucket_context != nullptr &&
                                  consume_result->token_bucket_context->shadowMode();
      if (!consume_result->allowed && !consume_shadow) {
        result = std::move(*consume_result);
      } else if (result.allowed && !consume_result->allowed) {
        result = std::move(*consume_result);
      } else if (result.token_bucket_context == nullptr &&
                 consume_result->token_bucket_context != nullptr) {
        result.token_bucket_context = std::move(consume_result->token_bucket_context);
        result.x_ratelimit_option = consume_result->x_ratelimit_option;
      }
    }
  }

  // The global limiter, route limiter, or connection level limiter all have longer life than the
  // request, so we can safely store the token bucket context reference.
  token_bucket_context_ = result.token_bucket_context;
  enable_x_rate_limit_headers_ =
      result.x_ratelimit_option ==
              RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED
          ? used_config_->enableXRateLimitHeaders()
          : result.x_ratelimit_option ==
                RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_DRAFT_VERSION_03;

  auto continue_request = [&]() {
    if (clear_route_cache) {
      if (auto downstream_cb = decoder_callbacks_->downstreamCallbacks();
          downstream_cb.has_value()) {
        downstream_cb->clearRouteCache();
        route_cache_cleared_ = true;
        // Drop raw references into the pre-clear route config so a subsequent SRDS refresh cannot
        // leave them dangling before onDestroy() re-reads the active route configs.
        used_config_ = *config_;
        used_configs_.clear();
      }
    }
    return Http::FilterHeadersStatus::Continue;
  };

  if (result.allowed) {
    used_config_->stats().ok_.inc();
    return continue_request();
  }

  used_config_->stats().rate_limited_.inc();

  if (!forced_reject && token_bucket_context_ != nullptr && token_bucket_context_->shadowMode()) {
    used_config_->stats().shadow_mode_.inc();
    return continue_request();
  }

  if (!is_enforced()) {
    used_config_->requestHeadersParser().evaluateHeaders(headers, decoder_callbacks_->streamInfo());
    return continue_request();
  }

  used_config_->stats().enforced_.inc();
  locally_rejected_ = true;

  decoder_callbacks_->sendLocalReply(
      used_config_->status(), "local_rate_limited",
      [this](Http::HeaderMap& headers) {
        used_config_->responseHeadersParser().evaluateHeaders(headers,
                                                              decoder_callbacks_->streamInfo());
        if (used_config_->enableRetryAfterHeader() && token_bucket_context_ != nullptr &&
            headers.get(HttpFilters::Common::RateLimit::RetryAfterHeaders::get().RetryAfter)
                .empty()) {
          // Clamp to at least one second to avoid telling clients to retry immediately, which could
          // cause a tight loop of 429 responses.
          const uint64_t retry_after_seconds =
              std::max<uint64_t>(1, token_bucket_context_->resetSeconds());
          headers.setCopy(HttpFilters::Common::RateLimit::RetryAfterHeaders::get().RetryAfter,
                          absl::StrCat(retry_after_seconds));
        }
      },
      used_config_->rateLimitedGrpcStatus(), "local_rate_limited");
  decoder_callbacks_->streamInfo().setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited);

  return Http::FilterHeadersStatus::StopIteration;
}

Http::FilterHeadersStatus Filter::encodeHeaders(Http::ResponseHeaderMap& headers, bool) {
  // We can never assume the decodeHeaders() was called before encodeHeaders().
  if (!token_bucket_context_) {
    return Http::FilterHeadersStatus::Continue;
  }

  if (enable_x_rate_limit_headers_) {
    headers.addReferenceKey(
        HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
        token_bucket_context_->maxTokens());
    headers.addReferenceKey(
        HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitRemaining,
        token_bucket_context_->remainingTokens());
    headers.addReferenceKey(
        HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitReset,
        token_bucket_context_->resetSeconds());
  }

  return Http::FilterHeadersStatus::Continue;
}

void Filter::onDestroy() {
  if (!rate_limit_enabled_) {
    return;
  }
  if (route_cache_cleared_) {
    initializeUsedConfigs();
  }
  if (override_option_ !=
      envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED) {
    consumeStreamDoneByConfigs();
    return;
  }
  // Completion accounting needs local descriptors and embedded apply_on_stream_done rate limits.
  // PEEK-mode configs skip completion accounting when this filter rejected the request locally,
  // matching global ratelimit's CONSUME mode while preserving legacy CONSUME-mode charging.
  if (!used_config_->hasDescriptors() || !used_config_->hasStreamDoneActions() ||
      (locally_rejected_ && used_config_->isPeekMode())) {
    return;
  }
  // Read the headers from the stream rather than keeping references to them.
  const auto request_headers = decoder_callbacks_->requestHeaders();
  if (!request_headers.has_value()) {
    return;
  }
  const auto response_headers = decoder_callbacks_->responseHeaders();
  std::vector<RateLimit::Descriptor> descriptors;
  used_config_->populateDescriptors(*request_headers, response_headers.ptr(),
                                    decoder_callbacks_->streamInfo(), descriptors,
                                    /*on_stream_done=*/true);
  if (descriptors.empty()) {
    return;
  }
  if (used_config_->rateLimitPerConnection()) {
    getPerConnectionRateLimiter().consumeDescriptors(descriptors);
  } else {
    used_config_->consumeDescriptors(descriptors);
  }
}

void Filter::consumeStreamDoneByConfigs() {
  const auto configs = appliedConfigs();
  auto should_consume = [&](const FilterConfig& config) {
    return config.hasStreamDoneActions() && !(locally_rejected_ && config.isPeekMode());
  };
  if (std::none_of(configs.begin(), configs.end(), should_consume)) {
    return;
  }
  // Read the headers from the stream rather than keeping references to them.
  const auto request_headers = decoder_callbacks_->requestHeaders();
  if (!request_headers.has_value()) {
    return;
  }
  const auto response_headers = decoder_callbacks_->responseHeaders();

  // Same as the request path: every applied level consumes its own shared token buckets with the
  // descriptors generated by its own rate limits.
  std::vector<RateLimit::Descriptor> descriptors;
  for (const FilterConfig& config : configs) {
    if (!should_consume(config)) {
      continue;
    }
    descriptors.clear();
    config.populateDescriptors(*request_headers, response_headers.ptr(),
                               decoder_callbacks_->streamInfo(), descriptors,
                               /*on_stream_done=*/true);
    config.consumeDescriptors(descriptors);
  }
}

Filters::Common::LocalRateLimit::LocalRateLimiterImpl::Result
Filter::evaluateDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                            std::vector<RateLimit::DescriptorStatus>* statuses) {
  if (!used_config_->rateLimitPerConnection()) {
    return used_config_->evaluateDescriptors(request_descriptors, statuses);
  }
  return evaluateLimiterDescriptors(getPerConnectionRateLimiter(), used_config_->isPeekMode(),
                                    request_descriptors, statuses);
}

Filters::Common::LocalRateLimit::LocalRateLimiterImpl& Filter::getPerConnectionRateLimiter() {
  // TODO(wbpcode): the limiter is stored under a single key, so the config of the first request
  // on a connection is used for all the following requests on it, even if they use other configs.
  ASSERT(used_config_->rateLimitPerConnection());

  auto typed_state =
      decoder_callbacks_->streamInfo().filterState()->getDataReadOnly<PerConnectionRateLimiter>(
          PerConnectionRateLimiter::key());

  if (typed_state == nullptr) {
    auto limiter = std::make_shared<PerConnectionRateLimiter>(
        used_config_->fillInterval(), used_config_->maxTokens(), used_config_->tokensPerFill(),
        used_config_->maxDynamicDescriptors(), decoder_callbacks_->dispatcher(),
        used_config_->descriptors(), used_config_->consumeDefaultTokenBucket());

    decoder_callbacks_->streamInfo().filterState()->setData(
        PerConnectionRateLimiter::key(), limiter, StreamInfo::FilterState::LifeSpan::Connection);
    return const_cast<Filters::Common::LocalRateLimit::LocalRateLimiterImpl&>(limiter->value());
  }

  return const_cast<Filters::Common::LocalRateLimit::LocalRateLimiterImpl&>(typed_state->value());
}

void Filter::initializeUsedConfigs() {
  used_configs_.clear();
  // In ascending order of specificity. Reverse it to put the most specific one first.
  const auto route_configs = Http::Utility::getAllPerFilterConfig<FilterConfig>(decoder_callbacks_);
  for (auto it = route_configs.rbegin(); it != route_configs.rend(); ++it) {
    used_configs_.push_back(*it);
  }
  // The filter level config is the least specific one.
  used_configs_.push_back(*config_);
  used_config_ = used_configs_.front().get();

  // The most specific set option wins.
  override_option_ =
      envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED;
  for (const FilterConfig& config : used_configs_) {
    if (config.rateLimitsOverrideOption() !=
        envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED) {
      override_option_ = config.rateLimitsOverrideOption();
      break;
    }
  }
}

absl::Span<const std::reference_wrapper<const FilterConfig>> Filter::appliedConfigs() const {
  return absl::MakeConstSpan(used_configs_)
      .subspan(0, override_option_ == envoy::extensions::common::ratelimit::v3::ALL_LEVELS
                      ? used_configs_.size()
                      : 1);
}

void Filter::logPopulatedDescriptors(absl::Span<const RateLimit::Descriptor> descriptors) const {
  if (ENVOY_LOG_CHECK_LEVEL(debug)) {
    for (const auto& request_descriptor : descriptors) {
      ENVOY_LOG(debug, "populate descriptor: {}", request_descriptor.toString());
    }
  }
}

void Filter::populateLevelDescriptors(const FilterConfig& config,
                                      const Http::RequestHeaderMap& headers,
                                      std::vector<RateLimit::Descriptor>& descriptors) const {
  descriptors.clear();

  // Every level only matches the descriptors generated by its own rate limits against its own
  // token buckets.
  if (config.hasRateLimitConfigs()) {
    config.populateDescriptors(headers, /*response_headers=*/nullptr,
                               decoder_callbacks_->streamInfo(), descriptors,
                               /*on_stream_done=*/false);
  }

  logPopulatedDescriptors(descriptors);
}

std::optional<Filters::Common::LocalRateLimit::LocalRateLimiter::Result>
Filter::evaluateByConfigs(const Http::RequestHeaderMap& headers, bool skip_peek) {
  ASSERT(used_config_.has_value());
  ASSERT(!used_configs_.empty());

  const auto configs = appliedConfigs();
  const bool has_peek =
      !skip_peek && std::any_of(configs.begin(), configs.end(),
                                [](const FilterConfig& config) { return config.isPeekMode(); });
  std::optional<Filters::Common::LocalRateLimit::LocalRateLimiter::Result> result;
  std::vector<RateLimit::Descriptor> level_descriptors;
  auto run_pass = [&](bool evaluate_peek) {
    for (const FilterConfig& config : configs) {
      if (evaluate_peek ? !config.isPeekMode() : config.isPeekMode()) {
        continue;
      }
      populateLevelDescriptors(config, headers, level_descriptors);

      // The per connection rate limiting is ignored and the shared token buckets are always used.
      auto level_result = config.evaluateDescriptors(level_descriptors, /*statuses=*/nullptr);

      const bool shadow = level_result.token_bucket_context != nullptr &&
                          level_result.token_bucket_context->shadowMode();
      if (!level_result.allowed && !shadow) {
        result = std::move(level_result);
        return false;
      }

      // Keep the result of the most specific level, or the first shadow mode rejection.
      if (!result.has_value() || (result->allowed && !level_result.allowed)) {
        result = std::move(level_result);
      }
    }
    return true;
  };

  if (has_peek && !run_pass(/*evaluate_peek=*/true)) {
    return result;
  }
  run_pass(/*evaluate_peek=*/false);
  return result;
}

Filters::Common::LocalRateLimit::LocalRateLimiter::Result
Filter::evaluatePeekConfigs(const Http::RequestHeaderMap& headers,
                            std::vector<RateLimit::Descriptor>& all_descriptors,
                            std::vector<RateLimit::DescriptorStatus>& all_statuses) {
  ASSERT(used_config_.has_value());
  ASSERT(!used_configs_.empty());

  std::optional<Filters::Common::LocalRateLimit::LocalRateLimiter::Result> result;
  bool saw_enforced_rejection = false;
  std::vector<RateLimit::Descriptor> level_descriptors;
  std::vector<RateLimit::DescriptorStatus> level_statuses;
  for (const FilterConfig& config : appliedConfigs()) {
    if (!config.isPeekMode()) {
      continue;
    }
    populateLevelDescriptors(config, headers, level_descriptors);

    auto level_result = config.evaluateDescriptors(level_descriptors, &level_statuses);
    ASSERT(level_statuses.size() == level_descriptors.size());
    all_descriptors.insert(all_descriptors.end(),
                           std::make_move_iterator(level_descriptors.begin()),
                           std::make_move_iterator(level_descriptors.end()));
    all_statuses.insert(all_statuses.end(), level_statuses.begin(), level_statuses.end());

    const bool shadow = level_result.token_bucket_context != nullptr &&
                        level_result.token_bucket_context->shadowMode();
    if (!level_result.allowed && !shadow) {
      if (!saw_enforced_rejection) {
        result = std::move(level_result);
        saw_enforced_rejection = true;
      }
      continue;
    }

    if (!saw_enforced_rejection &&
        (!result.has_value() || (result->allowed && !level_result.allowed))) {
      result = std::move(level_result);
    }
  }
  return result.value_or(Filters::Common::LocalRateLimit::LocalRateLimiter::Result{true, nullptr});
}

void Filter::populateDescriptors(std::vector<RateLimit::Descriptor>& descriptors,
                                 Http::RequestHeaderMap& headers) {
  const auto route = decoder_callbacks_->route();
  if (!route || !route->routeEntry()) {
    return;
  }

  const Router::RouteEntry* route_entry = route->routeEntry();
  // Get all applicable rate limit policy entries for the route.
  populateDescriptors(route_entry->rateLimitPolicy(), descriptors, headers);
  VhRateLimitOptions vh_rate_limit_option = getVirtualHostRateLimitOption(route);

  switch (vh_rate_limit_option) {
  case VhRateLimitOptions::Ignore:
    return;
  case VhRateLimitOptions::Include:
    populateDescriptors(route->virtualHost().rateLimitPolicy(), descriptors, headers);
    return;
  case VhRateLimitOptions::Override:
    if (route_entry->rateLimitPolicy().empty()) {
      populateDescriptors(route->virtualHost().rateLimitPolicy(), descriptors, headers);
    }
    return;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

void Filter::populateDescriptors(const Router::RateLimitPolicy& rate_limit_policy,
                                 std::vector<RateLimit::Descriptor>& descriptors,
                                 Http::RequestHeaderMap& headers) {
  for (const Router::RateLimitPolicyEntry& rate_limit :
       rate_limit_policy.getApplicableRateLimit(used_config_->stage())) {
    const std::string& disable_key = rate_limit.disableKey();

    if (!disable_key.empty()) {
      continue;
    }
    rate_limit.populateDescriptors(descriptors, used_config_->localInfo().clusterName(), headers,
                                   decoder_callbacks_->streamInfo());
  }
}

VhRateLimitOptions Filter::getVirtualHostRateLimitOption(OptRef<const Router::Route> route) {
  if (route->routeEntry()->includeVirtualHostRateLimits()) {
    vh_rate_limits_ = VhRateLimitOptions::Include;
  } else {
    switch (used_config_->virtualHostRateLimits()) {
      PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
    case envoy::extensions::common::ratelimit::v3::INCLUDE:
      vh_rate_limits_ = VhRateLimitOptions::Include;
      break;
    case envoy::extensions::common::ratelimit::v3::IGNORE:
      vh_rate_limits_ = VhRateLimitOptions::Ignore;
      break;
    case envoy::extensions::common::ratelimit::v3::OVERRIDE:
      vh_rate_limits_ = VhRateLimitOptions::Override;
      break;
    }
  }
  return vh_rate_limits_;
}

} // namespace LocalRateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
