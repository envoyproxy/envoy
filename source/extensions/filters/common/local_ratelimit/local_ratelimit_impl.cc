#include "source/extensions/filters/common/local_ratelimit/local_ratelimit_impl.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>

#include "envoy/runtime/runtime.h"
#include "envoy/type/v3/ratelimit_unit.pb.h"

#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace LocalRateLimit {

SINGLETON_MANAGER_REGISTRATION(local_ratelimit_share_provider_manager);

class DefaultEvenShareMonitor : public ShareProviderManager::ShareMonitor {
public:
  double getTokensShareFactor() const override { return share_factor_.load(); }
  double onLocalClusterUpdate(const Upstream::Cluster& cluster) override {
    ASSERT_IS_MAIN_OR_TEST_THREAD();
    // Count the hosts from the priority set instead of reading the membership_total gauge: the
    // gauge is a stat, so a stats matcher that excludes it would leave it at 0 and silently
    // disable the share.
    uint32_t num = 0;
    for (const auto& host_set : cluster.prioritySet().hostSetsPerPriority()) {
      num += host_set->hostCounts().hosts;
    }
    const double new_share_factor = num == 0 ? 1.0 : 1.0 / num;
    share_factor_.store(new_share_factor);
    return new_share_factor;
  }

private:
  std::atomic<double> share_factor_{1.0};
};

ShareProviderManager::ShareProviderManager(Event::Dispatcher& main_dispatcher,
                                           const Upstream::Cluster& cluster)
    : main_dispatcher_(main_dispatcher), cluster_(cluster) {
  // It's safe to capture the local cluster reference here because the local cluster is
  // guaranteed to be static cluster and should never be removed.
  handle_ = cluster_.prioritySet().addMemberUpdateCb(
      [this](const auto&, const auto&) { share_monitor_->onLocalClusterUpdate(cluster_); });
  share_monitor_ = std::make_shared<DefaultEvenShareMonitor>();
  share_monitor_->onLocalClusterUpdate(cluster_);
}

ShareProviderManager::~ShareProviderManager() {
  // Ensure the callback is unregistered on the main dispatcher thread.
  if (main_dispatcher_.isThreadSafe()) {
    handle_.reset();
    return;
  }
  main_dispatcher_.post([h = std::move(handle_)]() {});
}

ShareProviderSharedPtr
ShareProviderManager::getShareProvider(const ProtoLocalClusterRateLimit&) const {
  // TODO(wbpcode): we may want to support custom share provider in the future based on the
  // configuration.
  return share_monitor_;
}

ShareProviderManagerSharedPtr ShareProviderManager::singleton(Event::Dispatcher& dispatcher,
                                                              Upstream::ClusterManager& cm,
                                                              Singleton::Manager& manager) {
  return manager.getTyped<ShareProviderManager>(
      SINGLETON_MANAGER_REGISTERED_NAME(local_ratelimit_share_provider_manager),
      [&dispatcher, &cm]() -> Singleton::InstanceSharedPtr {
        const auto& local_cluster_name = cm.localClusterName();
        if (!local_cluster_name.has_value()) {
          return nullptr;
        }
        auto cluster = cm.getActiveOrWarmingCluster(local_cluster_name.value());
        if (!cluster.has_value()) {
          return nullptr;
        }
        return ShareProviderManagerSharedPtr{
            new ShareProviderManager(dispatcher, cluster.value().get())};
      });
}

RateLimitTokenBucket::RateLimitTokenBucket(uint64_t max_tokens, uint64_t tokens_per_fill,
                                           std::chrono::milliseconds fill_interval,
                                           TimeSource& time_source, bool shadow_mode)
    : token_bucket_(max_tokens, time_source,
                    // Calculate the fill rate in tokens per second.
                    tokens_per_fill / std::chrono::duration<double>(fill_interval).count()),
      tokens_per_fill_(tokens_per_fill), fill_interval_(fill_interval), shadow_mode_(shadow_mode),
      preserve_one_request_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.local_ratelimit_local_cluster_preserve_one_request")) {}
double RateLimitTokenBucket::requiredThreshold(double factor, uint64_t to_consume) const {
  ASSERT(!(factor <= 0.0 || factor > 1.0));
  const double max_tokens = token_bucket_.maxTokens();
  const double tokens = to_consume / factor;
  // Sharing can make the cost of a request larger than the bucket. If the request fits in the
  // bucket without sharing, admit it when the bucket holds max_tokens, but still consume the full
  // shared cost. The bucket goes below zero and the next request waits for the refill, so the
  // aggregate rate across the local cluster stays at the configured rate.
  return preserve_one_request_ && max_tokens > 0 && to_consume <= max_tokens
             ? std::min(tokens, max_tokens)
             : tokens;
}

bool RateLimitTokenBucket::consume(double factor, uint64_t to_consume, bool overdraft) {
  ASSERT(!(factor <= 0.0 || factor > 1.0));
  const double max_tokens = token_bucket_.maxTokens();
  // A cost of zero, such as a hits_addend that resolves to 0, is a check that consumes nothing. On
  // the request path it passes when the bucket holds what a cost of one needs, so a request path
  // that only checks a budget that stream completion charges still denies once the budget is spent.
  // With overdraft it borrows nothing, so it passes.
  const bool check_only =
      to_consume == 0 &&
      ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.local_ratelimit_zero_cost_probe");
  if (check_only && overdraft) {
    return true;
  }
  const uint64_t cost = check_only ? 1 : to_consume;
  const double tokens = cost / factor;
  const double threshold = requiredThreshold(factor, cost);
  if (check_only) {
    return token_bucket_.remainingTokens() >= threshold;
  }
  auto cb = [tokens, threshold, overdraft, max_tokens](double total) {
    if (overdraft) {
      // Borrow future tokens when the bucket is short, but by at most max_tokens, so a single
      // large cost can't block the bucket indefinitely.
      return std::max(0.0, std::min(tokens, total + max_tokens));
    }
    return total >= threshold ? tokens : 0.0;
  };
  return token_bucket_.consume(cb) != 0.0;
}

bool RateLimitTokenBucket::peek(double factor, uint64_t to_consume, bool is_refund,
                                RateLimit::DescriptorStatus* status) const {
  const double max_tokens = token_bucket_.maxTokens();
  const double remaining = token_bucket_.remainingTokens();
  // A zero-cost non-refund probe requires capacity for at least one request, matching consume().
  const uint64_t effective_cost = std::max<uint64_t>(1, to_consume);
  const double threshold = requiredThreshold(factor, effective_cost);
  const bool allowed = is_refund ? true : (max_tokens > 0.0 && remaining >= threshold);

  if (status != nullptr) {
    RateLimit::DescriptorStatus result;
    if (allowed) {
      result.code = RateLimit::DescriptorStatus::Code::Ok;
    } else if (shadow_mode_) {
      result.code = RateLimit::DescriptorStatus::Code::Ok;
      result.shadow_over_limit = true;
    } else {
      result.code = RateLimit::DescriptorStatus::Code::OverLimit;
    }

    const int64_t fill_ms = fill_interval_.count();
    if (max_tokens > 0.0 && fill_ms >= 1000 && fill_ms % 1000 == 0 &&
        fill_ms / 1000 <= std::numeric_limits<uint32_t>::max() &&
        tokens_per_fill_ <= std::numeric_limits<uint32_t>::max()) {
      result.current_limit = RateLimit::RateLimitOverride{
          static_cast<uint32_t>(tokens_per_fill_),
          envoy::type::v3::SECOND,
          static_cast<uint32_t>(fill_ms / 1000),
      };
    }

    result.limit_remaining = static_cast<uint64_t>(std::floor(std::max(0.0, remaining) * factor));

    if (max_tokens > 0.0) {
      if (allowed) {
        result.duration_until_reset = std::chrono::milliseconds(0);
      } else if (threshold <= max_tokens && token_bucket_.fillRate() > 0.0) {
        const double deficit = std::max(0.0, threshold - remaining);
        const double wait_ms = std::ceil((deficit / token_bucket_.fillRate()) * 1000.0);
        // Use strict '<' because static_cast<double>(INT64_MAX) rounds up to 2^63.
        constexpr double max_ms = static_cast<double>(std::chrono::milliseconds::max().count());
        result.duration_until_reset = (std::isfinite(wait_ms) && wait_ms < max_ms)
                                          ? std::chrono::milliseconds(static_cast<int64_t>(wait_ms))
                                          : std::chrono::milliseconds::max();
      }
    }

    *status = result;
  }

  return allowed;
}

void RateLimitTokenBucket::refill(uint64_t tokens) {
  if (tokens == 0) {
    return;
  }
  // Use a negative consumed value to add tokens back, capped so we never exceed max_tokens.
  token_bucket_.consume([tokens_to_refill = static_cast<double>(tokens),
                         max = token_bucket_.maxTokens()](double total) -> double {
    const double headroom = max - total;
    if (headroom <= 0) {
      return 0.0; // Already at or above max, nothing to refill.
    }
    // Return negative consumed = tokens added back, capped at available headroom.
    return -std::min(tokens_to_refill, headroom);
  });
}

LocalRateLimiterImpl::LocalRateLimiterImpl(
    const std::chrono::milliseconds fill_interval, const uint64_t max_tokens,
    const uint64_t tokens_per_fill, Event::Dispatcher& dispatcher,
    const Protobuf::RepeatedPtrField<
        envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>& descriptors,
    bool always_consume_default_token_bucket, ShareProviderSharedPtr shared_provider,
    uint32_t lru_size)
    : time_source_(dispatcher.timeSource()), share_provider_(std::move(shared_provider)),
      always_consume_default_token_bucket_(always_consume_default_token_bucket),
      shadow_mode_no_short_circuit_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.local_ratelimit_shadow_mode_no_short_circuit")) {
  // Ignore the default token bucket if fill_interval is 0 because 0 fill_interval means nothing
  // and has undefined behavior.
  if (fill_interval.count() > 0) {
    if (max_tokens == 0) {
      // max_tokens=0 means always reject; no token bucket needed.
      always_deny_default_ = true;
    } else {
      if (fill_interval < std::chrono::milliseconds(50)) {
        throw EnvoyException("local rate limit token bucket fill timer must be >= 50ms");
      }
      default_token_bucket_ = std::make_shared<RateLimitTokenBucket>(
          max_tokens, tokens_per_fill, fill_interval, time_source_, false);
    }
  }

  for (const auto& descriptor : descriptors) {
    RateLimit::LocalDescriptor new_descriptor;
    bool wildcard_found = false;
    new_descriptor.entries_.reserve(descriptor.entries_size());
    for (const auto& entry : descriptor.entries()) {
      if (entry.value().empty()) {
        wildcard_found = true;
      }
      new_descriptor.entries_.push_back({entry.key(), entry.value()});
    }

    const auto per_descriptor_max_tokens = descriptor.token_bucket().max_tokens();
    const auto per_descriptor_tokens_per_fill =
        PROTOBUF_GET_WRAPPED_OR_DEFAULT(descriptor.token_bucket(), tokens_per_fill, 1);
    const auto per_descriptor_fill_interval = std::chrono::milliseconds(
        PROTOBUF_GET_MS_OR_DEFAULT(descriptor.token_bucket(), fill_interval, 0));
    const auto shadow_mode = descriptor.shadow_mode();

    // Validate that the descriptor's fill interval is logically correct (same
    // constraint of >=50msec as for fill_interval). Skip the check when max_tokens=0
    // since the fill interval is irrelevant for an always-reject bucket.
    if (per_descriptor_max_tokens != 0 &&
        per_descriptor_fill_interval < std::chrono::milliseconds(50)) {
      throw EnvoyException("local rate limit descriptor token bucket fill timer must be >= 50ms");
    }

    if (wildcard_found) {
      DynamicDescriptorSharedPtr dynamic_descriptor = std::make_shared<DynamicDescriptor>(
          per_descriptor_max_tokens, per_descriptor_tokens_per_fill, per_descriptor_fill_interval,
          lru_size, dispatcher.timeSource(), shadow_mode);
      dynamic_descriptors_.addDescriptor(std::move(new_descriptor), std::move(dynamic_descriptor));
      continue;
    }
    RateLimitTokenBucketSharedPtr per_descriptor_token_bucket =
        std::make_shared<RateLimitTokenBucket>(
            per_descriptor_max_tokens, per_descriptor_tokens_per_fill, per_descriptor_fill_interval,
            time_source_, shadow_mode);
    auto result =
        descriptors_.emplace(std::move(new_descriptor), std::move(per_descriptor_token_bucket));
    if (!result.second) {
      throw EnvoyException(absl::StrCat("duplicate descriptor in the local rate descriptor: ",
                                        result.first->first.toString()));
    }
  }
}

LocalRateLimiterImpl::~LocalRateLimiterImpl() = default;

RateLimitTokenBucketSharedPtr
LocalRateLimiterImpl::getBucket(const RateLimit::Descriptor& descriptor) {
  auto iter = descriptors_.find(descriptor);
  return iter != descriptors_.end() ? iter->second : dynamic_descriptors_.getBucket(descriptor);
}

RateLimitTokenBucketConstSharedPtr
LocalRateLimiterImpl::findBucketForPeek(const RateLimit::Descriptor& descriptor) const {
  auto iter = descriptors_.find(descriptor);
  return iter != descriptors_.end() ? iter->second
                                    : dynamic_descriptors_.findBucketForPeek(descriptor);
}

void LocalRateLimiterImpl::consumeDescriptors(
    absl::Span<const RateLimit::Descriptor> request_descriptors) {
  const double share_factor =
      share_provider_ != nullptr ? share_provider_->getTokensShareFactor() : 1.0;
  for (const auto& descriptor : request_descriptors) {
    auto bucket = getBucket(descriptor);
    if (bucket == nullptr) {
      continue;
    }
    if (descriptor.is_negative_hits_ && descriptor.hits_addend_.has_value()) {
      bucket->refill(descriptor.hits_addend_.value());
    } else {
      bucket->consume(share_factor, descriptor.hits_addend_.value_or(1), /*overdraft=*/true);
    }
  }
}

namespace {
// The cost a request pays against a descriptor. A cost of zero from the config is a check that
// consumes nothing. A formatted cost below one, such as a request header a client sets, charges
// one, as a cost of one does.
uint64_t requestCost(const RateLimit::Descriptor& descriptor) {
  const uint64_t cost = descriptor.hits_addend_.value_or(1);
  if (cost == 0 && descriptor.hits_addend_formatted_ &&
      ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.local_ratelimit_zero_cost_probe")) {
    return 1;
  }
  return cost;
}
} // namespace

struct MatchResult {
  RateLimitTokenBucketSharedPtr token_bucket;
  std::reference_wrapper<const RateLimit::Descriptor> request_descriptor;
};

LocalRateLimiterImpl::Result
LocalRateLimiterImpl::requestAllowed(absl::Span<const RateLimit::Descriptor> request_descriptors) {
  // In most cases the request descriptors has only few elements. We use a inlined vector to
  // avoid heap allocation.
  absl::InlinedVector<MatchResult, 8> matched_results;

  // Find all matched descriptors.
  for (const auto& request_descriptor : request_descriptors) {
    auto token_bucket = getBucket(request_descriptor);
    if (token_bucket != nullptr) {
      matched_results.push_back(MatchResult{std::move(token_bucket), request_descriptor});
    }
  }

  if (matched_results.size() > 1) {
    // Sort the matched descriptors by token bucket fill rate to ensure the descriptor with the
    // smallest fill rate is consumed first.
    std::stable_sort(matched_results.begin(), matched_results.end(),
                     [](const auto& lhs, const auto& rhs) {
                       return lhs.token_bucket->fillRate() < rhs.token_bucket->fillRate();
                     });
  }

  const double share_factor =
      share_provider_ != nullptr ? share_provider_->getTokensShareFactor() : 1.0;

  std::optional<MatchResult> first_failed_shadow_result;

  // See if the request is forbidden by any of the matched descriptors.
  for (const auto& match_result : matched_results) {
    const auto& desc = match_result.request_descriptor.get();
    bool allowed = true;
    if (desc.is_negative_hits_ && desc.hits_addend_.has_value()) {
      // Negative addend means refill tokens instead of consuming.
      match_result.token_bucket->refill(desc.hits_addend_.value());
    } else {
      allowed = match_result.token_bucket->consume(share_factor, requestCost(desc));
    }

    if (!allowed) {
      if (shadow_mode_no_short_circuit_ && match_result.token_bucket->shadowMode()) {
        // A shadow mode descriptor never denies the request by itself, so keep evaluating the
        // remaining descriptors and the default token bucket.
        if (!first_failed_shadow_result.has_value()) {
          first_failed_shadow_result = match_result;
        }
        continue;
      }
      // If the request is forbidden by a descriptor, return the result and the descriptor
      // token bucket.
      return {false, std::shared_ptr<TokenBucketContext>(match_result.token_bucket),
              desc.x_ratelimit_option_};
    }
    ENVOY_LOG(trace,
              "request allowed by descriptor with fill rate: {}, maxToken: {}, remainingToken {}",
              match_result.token_bucket->fillRate(), match_result.token_bucket->maxTokens(),
              match_result.token_bucket->remainingTokens());
  }

  // See if the request is forbidden by the default token bucket.
  if (matched_results.empty() || always_consume_default_token_bucket_) {
    if (default_token_bucket_ == nullptr) {
      if (always_deny_default_) {
        return {false, nullptr};
      }
    } else {
      if (const bool result = default_token_bucket_->consume(share_factor); !result) {
        // If the request is forbidden by the default token bucket, return the result and the
        // default token bucket.
        return {false, std::shared_ptr<TokenBucketContext>(default_token_bucket_),
                RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED};
      }
    }
  }

  // All enforced rate limits passed. If any shadow mode descriptor failed consume(), return that
  // result.
  if (first_failed_shadow_result.has_value()) {
    return {false, std::shared_ptr<TokenBucketContext>(first_failed_shadow_result->token_bucket),
            first_failed_shadow_result->request_descriptor.get().x_ratelimit_option_};
  }

  if (matched_results.empty() || always_consume_default_token_bucket_) {
    if (default_token_bucket_ == nullptr) {
      return {
          true,
          matched_results.empty()
              ? std::shared_ptr<TokenBucketContext>(nullptr)
              : std::shared_ptr<TokenBucketContext>(matched_results[0].token_bucket),
          matched_results.empty()
              ? RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED
              : matched_results[0].request_descriptor.get().x_ratelimit_option_,
      };
    }

    // If the request is allowed then return the result the token bucket. The descriptor
    // token bucket will be selected as priority if it exists.
    return {true, matched_results.empty() ? default_token_bucket_ : matched_results[0].token_bucket,
            matched_results.empty()
                ? RateLimit::XRateLimitOption::RateLimit_XRateLimitOption_UNSPECIFIED
                : matched_results[0].request_descriptor.get().x_ratelimit_option_};
  }

  ASSERT(!matched_results.empty());
  std::shared_ptr<TokenBucketContext> bucket_context =
      std::shared_ptr<TokenBucketContext>(matched_results[0].token_bucket);
  return {true, bucket_context, matched_results[0].request_descriptor.get().x_ratelimit_option_};
}

LocalRateLimiterImpl::Result
LocalRateLimiterImpl::peekDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                                      std::vector<RateLimit::DescriptorStatus>* statuses) const {
  if (statuses != nullptr) {
    statuses->assign(request_descriptors.size(), RateLimit::DescriptorStatus{});
  }

  const double share_factor =
      share_provider_ != nullptr ? share_provider_->getTokensShareFactor() : 1.0;

  struct EvaluatedMatch {
    RateLimitTokenBucketConstSharedPtr token_bucket;
    RateLimit::XRateLimitOption x_ratelimit_option;
  };
  std::optional<EvaluatedMatch> slowest_matched;
  std::optional<EvaluatedMatch> slowest_failed_enforced;
  std::optional<EvaluatedMatch> slowest_failed_shadow;

  auto pick_slower = [](std::optional<EvaluatedMatch>& current,
                        const RateLimitTokenBucketConstSharedPtr& bucket,
                        RateLimit::XRateLimitOption option) {
    if (!current.has_value() || bucket->fillRate() < current->token_bucket->fillRate()) {
      current = EvaluatedMatch{bucket, option};
    }
  };

  for (size_t i = 0; i < request_descriptors.size(); ++i) {
    const RateLimit::Descriptor& desc = request_descriptors[i];
    auto bucket = findBucketForPeek(desc);
    if (bucket == nullptr) {
      continue;
    }

    pick_slower(slowest_matched, bucket, desc.x_ratelimit_option_);

    const uint64_t to_consume = desc.hits_addend_.value_or(1);
    const bool is_refund = desc.is_negative_hits_ && desc.hits_addend_.has_value();
    const bool allowed = bucket->peek(share_factor, to_consume, is_refund,
                                      statuses != nullptr ? &(*statuses)[i] : nullptr);

    if (!allowed) {
      if (bucket->shadowMode()) {
        pick_slower(slowest_failed_shadow, bucket, desc.x_ratelimit_option_);
      } else {
        pick_slower(slowest_failed_enforced, bucket, desc.x_ratelimit_option_);
      }
    }
  }

  if (slowest_failed_enforced.has_value()) {
    return {false, slowest_failed_enforced->token_bucket,
            slowest_failed_enforced->x_ratelimit_option};
  }

  if (slowest_failed_shadow.has_value()) {
    return {false, slowest_failed_shadow->token_bucket, slowest_failed_shadow->x_ratelimit_option};
  }

  if (slowest_matched.has_value()) {
    return {true, slowest_matched->token_bucket, slowest_matched->x_ratelimit_option};
  }

  return {true, nullptr};
}

// Compare the request descriptor entries with the user descriptor entries. If all non-empty user
// descriptor values match the request descriptor values, return true
bool DynamicDescriptorMap::matchDescriptorEntries(
    const std::vector<RateLimit::DescriptorEntry>& request_entries,
    const std::vector<RateLimit::DescriptorEntry>& config_entries) const {
  // Check for equality of sizes
  if (request_entries.size() != config_entries.size()) {
    return false;
  }

  for (size_t i = 0; i < request_entries.size(); ++i) {
    // Check if the keys are equal.
    if (request_entries[i].key_ != config_entries[i].key_) {
      return false;
    }

    // Check values are equal or wildcard value is used.
    if (config_entries[i].value_.empty()) {
      continue;
    }
    if (request_entries[i].value_ != config_entries[i].value_) {
      return false;
    }
  }
  return true;
}

void DynamicDescriptorMap::addDescriptor(const RateLimit::LocalDescriptor& config_descriptor,
                                         DynamicDescriptorSharedPtr dynamic_descriptor) {
  auto result = config_descriptors_.emplace(config_descriptor, std::move(dynamic_descriptor));
  if (!result.second) {
    throw EnvoyException(absl::StrCat("duplicate descriptor in the local rate descriptor: ",
                                      result.first->first.toString()));
  }
}

RateLimitTokenBucketSharedPtr
DynamicDescriptorMap::getBucket(const RateLimit::Descriptor& request_descriptor) {
  for (const auto& pair : config_descriptors_) {
    const auto& config_descriptor = pair.first;
    if (!matchDescriptorEntries(request_descriptor.entries_, config_descriptor.entries_)) {
      continue;
    }

    // here is when a user configured wildcard descriptor matches the request descriptor.
    return pair.second->addOrGetDescriptor(request_descriptor);
  }
  return nullptr;
}

RateLimitTokenBucketConstSharedPtr
DynamicDescriptorMap::findBucketForPeek(const RateLimit::Descriptor& request_descriptor) const {
  for (const auto& pair : config_descriptors_) {
    const auto& config_descriptor = pair.first;
    if (!matchDescriptorEntries(request_descriptor.entries_, config_descriptor.entries_)) {
      continue;
    }

    return pair.second->findBucketForPeek(request_descriptor);
  }
  return nullptr;
}

DynamicDescriptor::DynamicDescriptor(uint64_t per_descriptor_max_tokens,
                                     uint64_t per_descriptor_tokens_per_fill,
                                     std::chrono::milliseconds per_descriptor_fill_interval,
                                     uint32_t lru_size, TimeSource& time_source, bool shadow_mode)
    : max_tokens_(per_descriptor_max_tokens), tokens_per_fill_(per_descriptor_tokens_per_fill),
      fill_interval_(per_descriptor_fill_interval), lru_size_(lru_size), time_source_(time_source),
      shadow_mode_(shadow_mode),
      untouched_bucket_(std::make_shared<RateLimitTokenBucket>(
          max_tokens_, tokens_per_fill_, fill_interval_, time_source_, shadow_mode_)) {}

RateLimitTokenBucketConstSharedPtr
DynamicDescriptor::findBucketForPeek(const RateLimit::Descriptor& request_descriptor) const {
  absl::ReaderMutexLock lock(dyn_desc_lock_);
  auto iter = dynamic_descriptors_.find(request_descriptor);
  return iter != dynamic_descriptors_.end() ? iter->second.first : untouched_bucket_;
}

RateLimitTokenBucketSharedPtr
DynamicDescriptor::addOrGetDescriptor(const RateLimit::Descriptor& request_descriptor) {
  absl::WriterMutexLock lock(dyn_desc_lock_);
  auto iter = dynamic_descriptors_.find(request_descriptor);
  if (iter != dynamic_descriptors_.end()) {
    if (iter->second.second != lru_list_.begin()) {
      lru_list_.splice(lru_list_.begin(), lru_list_, iter->second.second);
    }
    return iter->second.first;
  }
  // add a new descriptor to the set along with its token bucket
  RateLimitTokenBucketSharedPtr per_descriptor_token_bucket;
  ENVOY_LOG(trace, "creating atomic token bucket for dynamic descriptor");
  ENVOY_LOG(trace, "max_tokens: {}, tokens_per_fill: {}, fill_interval: {}", max_tokens_,
            tokens_per_fill_, std::chrono::duration<double>(fill_interval_).count());
  per_descriptor_token_bucket = std::make_shared<RateLimitTokenBucket>(
      max_tokens_, tokens_per_fill_, fill_interval_, time_source_, shadow_mode_);

  ENVOY_LOG(trace, "DynamicDescriptor::addorGetDescriptor: adding dynamic descriptor: {}",
            request_descriptor.toString());
  lru_list_.emplace_front(request_descriptor);
  auto result = dynamic_descriptors_.emplace(
      request_descriptor, std::pair(per_descriptor_token_bucket, lru_list_.begin()));
  auto token_bucket = result.first->second.first;
  if (lru_list_.size() > lru_size_) {
    ENVOY_LOG(trace,
              "DynamicDescriptor::addorGetDescriptor: lru_size({}) overflow. Removing dynamic "
              "descriptor: {}",
              lru_size_, lru_list_.back().toString());
    dynamic_descriptors_.erase(lru_list_.back());
    lru_list_.pop_back();
  }
  ASSERT(lru_list_.size() == dynamic_descriptors_.size());
  return token_bucket;
}

} // namespace LocalRateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
