#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <vector>

#include "envoy/extensions/filters/http/local_ratelimit/v3/local_rate_limit.pb.h"
#include "envoy/http/filter.h"
#include "envoy/local_info/local_info.h"
#include "envoy/ratelimit/ratelimit.h"
#include "envoy/runtime/runtime.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/assert.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/router/header_parser.h"
#include "source/common/runtime/runtime_protos.h"
#include "source/extensions/filters/common/local_ratelimit/local_ratelimit_impl.h"
#include "source/extensions/filters/common/ratelimit/ratelimit.h"
#include "source/extensions/filters/common/ratelimit_config/ratelimit_config.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "absl/container/inlined_vector.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace LocalRateLimitFilter {

/**
 * All local rate limit stats. @see stats_macros.h
 */
#define ALL_LOCAL_RATE_LIMIT_STATS(COUNTER)                                                        \
  COUNTER(enabled)                                                                                 \
  COUNTER(enforced)                                                                                \
  COUNTER(rate_limited)                                                                            \
  COUNTER(ok)                                                                                      \
  COUNTER(shadow_mode)                                                                             \
  COUNTER(over_limit_overridden)

/**
 * Struct definition for all local rate limit stats. @see stats_macros.h
 */
struct LocalRateLimitStats {
  ALL_LOCAL_RATE_LIMIT_STATS(GENERATE_COUNTER_STRUCT)
};

/**
 * Type of virtual host rate limit options
 */
enum class VhRateLimitOptions { Override, Include, Ignore };

class PerConnectionRateLimiter : public StreamInfo::FilterState::Object {
public:
  PerConnectionRateLimiter(
      const std::chrono::milliseconds& fill_interval, uint32_t max_tokens, uint32_t tokens_per_fill,
      uint32_t max_dynamic_descriptors, Envoy::Event::Dispatcher& dispatcher,
      const Protobuf::RepeatedPtrField<
          envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>& descriptor,
      bool always_consume_default_token_bucket)
      : rate_limiter_(fill_interval, max_tokens, tokens_per_fill, dispatcher, descriptor,
                      always_consume_default_token_bucket, nullptr, max_dynamic_descriptors) {}
  static const std::string& key();
  const Filters::Common::LocalRateLimit::LocalRateLimiterImpl& value() const {
    return rate_limiter_;
  }

private:
  Filters::Common::LocalRateLimit::LocalRateLimiterImpl rate_limiter_;
};

/**
 * Global configuration for the HTTP local rate limit filter.
 */
class FilterConfig : public Router::RouteSpecificFilterConfig,
                     Logger::Loggable<Logger::Id::config> {
public:
  FilterConfig(const envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit& config,
               Server::Configuration::CommonFactoryContext& context, Stats::Scope& scope,
               absl::Status& creation_status, const bool per_route = false);
  ~FilterConfig() override {
    // Ensure that the rate limiter and the share provider manager are destroyed on the main
    // thread. The rate limiter owns a fill timer created on that thread. The share provider
    // manager is an unpinned singleton, so the singleton manager only holds a weak reference to it
    // and this configuration may own the last strong one; it in turn owns a cluster membership
    // callback handle that must be de-registered on the main thread. A route level configuration
    // can be released on a worker thread when an RDS update replaces the route configuration.
    dispatcher_.post([rate_limiter = std::move(rate_limiter_),
                      share_provider_manager = std::move(share_provider_manager_)]() mutable {
      rate_limiter.reset();
      share_provider_manager.reset();
    });
  }
  const LocalInfo::LocalInfo& localInfo() const { return local_info_; }
  Runtime::Loader& runtime() { return runtime_; }
  Filters::Common::LocalRateLimit::LocalRateLimiter::Result
  requestAllowed(absl::Span<const RateLimit::Descriptor> request_descriptors) const;
  Filters::Common::LocalRateLimit::LocalRateLimiter::Result
  evaluateDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                      std::vector<RateLimit::DescriptorStatus>* statuses = nullptr) const;
  void consumeDescriptors(absl::Span<const RateLimit::Descriptor> descriptors) const {
    rate_limiter_->consumeDescriptors(descriptors);
  }
  bool isPeekMode() const {
    return request_mode_ ==
           envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit::PEEK;
  }
  const Envoy::RateLimit::ResponseConsumer* responseConsumer() const {
    return response_consumer_.get();
  }
  bool enabled() const;
  bool enforced() const;
  LocalRateLimitStats& stats() const { return stats_; }
  const Router::HeaderParser& responseHeadersParser() const { return *response_headers_parser_; }
  const Router::HeaderParser& requestHeadersParser() const { return *request_headers_parser_; }
  Http::Code status() const { return status_; }
  uint64_t stage() const { return stage_; }
  bool hasDescriptors() const { return has_descriptors_; }
  bool hasStreamDoneActions() const { return has_stream_done_actions_; }
  const std::chrono::milliseconds& fillInterval() const { return fill_interval_; }
  uint32_t maxTokens() const { return max_tokens_; }
  uint32_t tokensPerFill() const { return tokens_per_fill_; }
  uint32_t maxDynamicDescriptors() const { return max_dynamic_descriptors_; }
  const Protobuf::RepeatedPtrField<
      envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>&
  descriptors() const {
    return descriptors_;
  }
  bool rateLimitPerConnection() const { return rate_limit_per_connection_; }
  bool enableXRateLimitHeaders() const { return enable_x_rate_limit_headers_; }
  bool enableRetryAfterHeader() const { return enable_retry_after_header_; }
  envoy::extensions::common::ratelimit::v3::VhRateLimitsOptions virtualHostRateLimits() const {
    return vh_rate_limits_;
  }
  envoy::extensions::common::ratelimit::v3::RateLimitsOverrideOption
  rateLimitsOverrideOption() const {
    return rate_limits_override_option_;
  }
  bool consumeDefaultTokenBucket() const { return always_consume_default_token_bucket_; }
  const std::optional<Grpc::Status::GrpcStatus> rateLimitedGrpcStatus() const {
    return rate_limited_grpc_status_;
  }

  bool hasRateLimitConfigs() const {
    ASSERT(rate_limit_config_ != nullptr);
    return !rate_limit_config_->empty();
  }

  void populateDescriptors(const Http::RequestHeaderMap& headers,
                           const Http::ResponseHeaderMap* response_headers,
                           const StreamInfo::StreamInfo& info,
                           Filters::Common::RateLimit::RateLimitDescriptors& descriptors,
                           bool on_stream_done) const {
    ASSERT(rate_limit_config_ != nullptr);
    rate_limit_config_->populateDescriptors(headers, response_headers, info,
                                            local_info_.clusterName(), descriptors, on_stream_done);
  }

private:
  friend class FilterTest;

  static LocalRateLimitStats generateStats(const std::string& prefix, Stats::Scope& scope);

  static Http::Code toErrorCode(uint64_t status) {
    const auto code = static_cast<Http::Code>(status);
    if (code >= Http::Code::BadRequest) {
      return code;
    }
    return Http::Code::TooManyRequests;
  }

  Event::Dispatcher& dispatcher_;
  const Http::Code status_;
  mutable LocalRateLimitStats stats_;
  const std::chrono::milliseconds fill_interval_;
  const uint32_t max_tokens_;
  const uint32_t tokens_per_fill_;
  const uint32_t max_dynamic_descriptors_;
  const Protobuf::RepeatedPtrField<
      envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>
      descriptors_;
  const bool rate_limit_per_connection_;
  const bool always_consume_default_token_bucket_{};
  Filters::Common::LocalRateLimit::ShareProviderManagerSharedPtr share_provider_manager_;
  std::unique_ptr<Filters::Common::LocalRateLimit::LocalRateLimiterImpl> rate_limiter_;
  const LocalInfo::LocalInfo& local_info_;
  Runtime::Loader& runtime_;
  const std::optional<Envoy::Runtime::FractionalPercent> filter_enabled_;
  const std::optional<Envoy::Runtime::FractionalPercent> filter_enforced_;
  Router::HeaderParserPtr response_headers_parser_;
  Router::HeaderParserPtr request_headers_parser_;
  const uint64_t stage_;
  const bool has_descriptors_;
  const bool has_stream_done_actions_;
  const bool enable_x_rate_limit_headers_;
  const bool enable_retry_after_header_ = false;
  const envoy::extensions::common::ratelimit::v3::VhRateLimitsOptions vh_rate_limits_;
  const envoy::extensions::common::ratelimit::v3::RateLimitsOverrideOption
      rate_limits_override_option_{};
  const envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit::RequestMode
      request_mode_{};
  const std::optional<Grpc::Status::GrpcStatus> rate_limited_grpc_status_;
  std::unique_ptr<Extensions::Filters::Common::RateLimit::RateLimitConfig> rate_limit_config_;
  Envoy::RateLimit::ResponseConsumerPtr response_consumer_;
};

using FilterConfigSharedPtr = std::shared_ptr<FilterConfig>;

/**
 * HTTP local rate limit filter. Depending on the route configuration, this filter calls consults
 * with local token bucket before allowing further filter iteration.
 */
class Filter : public Http::PassThroughFilter, Logger::Loggable<Logger::Id::filter> {
public:
  Filter(FilterConfigSharedPtr config);

  // Http::StreamFilterBase
  void onDestroy() override;

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;

  // Http::StreamEncoderFilter
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override;

private:
  friend class FilterTest;

  // Resolves the configs and the rate limits override option of the current request.
  void initializeUsedConfigs();
  // The used configs applied based on the override option, from the most specific one.
  absl::Span<const std::reference_wrapper<const FilterConfig>> appliedConfigs() const;
  // Consumes the apply_on_stream_done descriptors of the applied configs at completion.
  void consumeStreamDoneByConfigs();
  // Applies the embedded rate limits of the used configs based on the override option with normal
  // short-circuiting. Evaluates PEEK-mode configs before CONSUME-mode configs so a rejected PEEK
  // level does not burn tokens from CONSUME levels. When skip_peek is true, PEEK-mode configs are
  // skipped and nullopt is returned if no applied config uses CONSUME mode.
  std::optional<Filters::Common::LocalRateLimit::LocalRateLimiter::Result>
  evaluateByConfigs(const Http::RequestHeaderMap& headers, bool skip_peek = false);
  // Evaluates only PEEK-mode applied configs without short-circuiting, aggregating their
  // descriptors and per-descriptor statuses for a response_consumer.
  Filters::Common::LocalRateLimit::LocalRateLimiter::Result
  evaluatePeekConfigs(const Http::RequestHeaderMap& headers,
                      std::vector<RateLimit::Descriptor>& all_descriptors,
                      std::vector<RateLimit::DescriptorStatus>& all_statuses);
  void logPopulatedDescriptors(absl::Span<const RateLimit::Descriptor> descriptors) const;
  void populateLevelDescriptors(const FilterConfig& config, const Http::RequestHeaderMap& headers,
                                std::vector<RateLimit::Descriptor>& descriptors) const;
  void populateDescriptors(std::vector<RateLimit::Descriptor>& descriptors,
                           Http::RequestHeaderMap& headers);
  void populateDescriptors(const Router::RateLimitPolicy& rate_limit_policy,
                           std::vector<RateLimit::Descriptor>& descriptors,
                           Http::RequestHeaderMap& headers);
  VhRateLimitOptions getVirtualHostRateLimitOption(OptRef<const Router::Route> route);
  Filters::Common::LocalRateLimit::LocalRateLimiterImpl& getPerConnectionRateLimiter();
  Filters::Common::LocalRateLimit::LocalRateLimiter::Result
  evaluateDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                      std::vector<RateLimit::DescriptorStatus>* statuses = nullptr);

  FilterConfigSharedPtr config_;
  // Actual config used for the current request. Is config_ by default, but can be overridden by
  // per-route config. Always points to the first of used_configs_ after decodeHeaders().
  OptRef<const FilterConfig> used_config_;
  // All configs of the current request, from the most specific to the least specific (filter
  // level). The first one is the used config.
  absl::InlinedVector<std::reference_wrapper<const FilterConfig>, 4> used_configs_;
  envoy::extensions::common::ratelimit::v3::RateLimitsOverrideOption override_option_{};
  std::shared_ptr<const Filters::Common::LocalRateLimit::TokenBucketContext> token_bucket_context_;
  // Whether X-RateLimit-* headers should be emitted in encodeHeaders(), captured while
  // used_config_ is guaranteed valid before any clearRouteCache() reset.
  bool enable_x_rate_limit_headers_{false};
  // Whether decodeHeaders() ran with the filter enabled. Completion accounting respects it.
  bool rate_limit_enabled_{false};
  // Whether a response_consumer triggered clearRouteCache() during decodeHeaders().
  bool route_cache_cleared_{false};
  // Whether this filter rejected the request locally via sendLocalReply() during decodeHeaders().
  bool locally_rejected_{false};

  VhRateLimitOptions vh_rate_limits_;
};

} // namespace LocalRateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
