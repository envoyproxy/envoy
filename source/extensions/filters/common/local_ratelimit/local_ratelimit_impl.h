#pragma once

#include <algorithm>
#include <chrono>
#include <ratio>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/extensions/common/ratelimit/v3/ratelimit.pb.h"
#include "envoy/ratelimit/ratelimit.h"
#include "envoy/singleton/instance.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/thread_synchronizer.h"
#include "source/common/common/token_bucket_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/common/local_ratelimit/local_ratelimit.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace LocalRateLimit {

class LocalRateLimiterImpl;
class RateLimitTokenBucket;
using RateLimitTokenBucketSharedPtr = std::shared_ptr<RateLimitTokenBucket>;
using RateLimitTokenBucketConstSharedPtr = std::shared_ptr<const RateLimitTokenBucket>;
using ProtoLocalClusterRateLimit = envoy::extensions::common::ratelimit::v3::LocalClusterRateLimit;

class DynamicDescriptor : public Logger::Loggable<Logger::Id::rate_limit_quota> {
public:
  DynamicDescriptor(uint64_t max_tokens, uint64_t tokens_per_fill,
                    std::chrono::milliseconds fill_interval, uint32_t lru_size,
                    TimeSource& time_source, bool shadow_mode);
  // add a new user configured descriptor to the set.
  RateLimitTokenBucketSharedPtr addOrGetDescriptor(const RateLimit::Descriptor& request_descriptor);
  // Read-only lookup for PEEK mode: returns the existing bucket on hit, or an immutable untouched
  // bucket template on miss without mutating the cache or LRU order.
  RateLimitTokenBucketConstSharedPtr
  findBucketForPeek(const RateLimit::Descriptor& request_descriptor) const;

private:
  using LruList = std::list<RateLimit::Descriptor>;

  mutable absl::Mutex dyn_desc_lock_;
  RateLimit::Descriptor::Map<std::pair<RateLimitTokenBucketSharedPtr, LruList::iterator>>
      dynamic_descriptors_ ABSL_GUARDED_BY(dyn_desc_lock_);

  uint64_t max_tokens_;
  uint64_t tokens_per_fill_;
  const std::chrono::milliseconds fill_interval_;
  LruList lru_list_;
  uint32_t lru_size_;
  TimeSource& time_source_;
  const bool shadow_mode_{false};
  const RateLimitTokenBucketConstSharedPtr untouched_bucket_;
};

using DynamicDescriptorSharedPtr = std::shared_ptr<DynamicDescriptor>;

class DynamicDescriptorMap : public Logger::Loggable<Logger::Id::rate_limit_quota> {
public:
  // add a new user configured descriptor to the set.
  void addDescriptor(const RateLimit::LocalDescriptor& descriptor,
                     DynamicDescriptorSharedPtr dynamic_descriptor);
  // pass request_descriptors to the dynamic descriptor set to get the token bucket.
  RateLimitTokenBucketSharedPtr getBucket(const RateLimit::Descriptor&);
  // Read-only lookup for PEEK mode without mutating dynamic descriptor caches.
  RateLimitTokenBucketConstSharedPtr findBucketForPeek(const RateLimit::Descriptor&) const;

private:
  bool matchDescriptorEntries(const std::vector<RateLimit::DescriptorEntry>& request_entries,
                              const std::vector<RateLimit::DescriptorEntry>& user_entries) const;
  RateLimit::LocalDescriptor::Map<DynamicDescriptorSharedPtr> config_descriptors_;
};

class ShareProvider {
public:
  virtual ~ShareProvider() = default;
  // The share of the tokens. This method should be thread-safe.
  virtual double getTokensShareFactor() const PURE;
};
using ShareProviderSharedPtr = std::shared_ptr<ShareProvider>;

class ShareProviderManager;
using ShareProviderManagerSharedPtr = std::shared_ptr<ShareProviderManager>;

class ShareProviderManager : public Singleton::Instance {
public:
  ShareProviderSharedPtr getShareProvider(const ProtoLocalClusterRateLimit& config) const;
  ~ShareProviderManager() override;

  static ShareProviderManagerSharedPtr singleton(Event::Dispatcher& dispatcher,
                                                 Upstream::ClusterManager& cm,
                                                 Singleton::Manager& manager);

  class ShareMonitor : public ShareProvider {
  public:
    virtual double onLocalClusterUpdate(const Upstream::Cluster& cluster) PURE;
  };
  using ShareMonitorSharedPtr = std::shared_ptr<ShareMonitor>;

private:
  ShareProviderManager(Event::Dispatcher& main_dispatcher, const Upstream::Cluster& cluster);

  Event::Dispatcher& main_dispatcher_;
  const Upstream::Cluster& cluster_;
  Envoy::Common::CallbackHandlePtr handle_;
  ShareMonitorSharedPtr share_monitor_;
};
using ShareProviderManagerSharedPtr = std::shared_ptr<ShareProviderManager>;

class RateLimitTokenBucket : public TokenBucketContext,
                             public Logger::Loggable<Logger::Id::local_rate_limit> {
public:
  RateLimitTokenBucket(uint64_t max_tokens, uint64_t tokens_per_fill,
                       std::chrono::milliseconds fill_interval, TimeSource& time_source,
                       bool shadow_mode);

  // RateLimitTokenBucket
  // With overdraft, the cost is consumed even when the bucket is short, and the bucket can go
  // below zero by at most max_tokens. Later requests wait until the refill repays the debt.
  // Returns false only when the bucket is already at the debt cap.
  // A cost of zero consumes nothing. Without overdraft it passes when the bucket could admit a cost
  // of one, so a request path that only checks the budget still denies once it is spent, and with
  // overdraft it always passes. The runtime guard
  // envoy.reloadable_features.local_ratelimit_zero_cost_probe set to false restores the denial.
  bool consume(double factor = 1.0, uint64_t tokens = 1, bool overdraft = false);
  // Checks whether `to_consume` tokens can be consumed from a single remaining-token snapshot
  // without mutating the bucket, and optionally populates `status` from that same snapshot.
  // A non-refund check with `to_consume == 0` requires capacity for one request, matching
  // consume().
  bool peek(double factor = 1.0, uint64_t to_consume = 1, bool is_refund = false,
            RateLimit::DescriptorStatus* status = nullptr) const;
  // Refill tokens back to the bucket, capped at max_tokens.
  void refill(uint64_t tokens);
  double fillRate() const { return token_bucket_.fillRate(); }
  std::chrono::milliseconds fillInterval() const { return fill_interval_; }

  bool shadowMode() const override { return shadow_mode_; }
  uint64_t maxTokens() const override { return static_cast<uint64_t>(token_bucket_.maxTokens()); }
  uint64_t remainingTokens() const override {
    // The bucket can go below zero when a shared request consumes future tokens.
    return static_cast<uint64_t>(std::max(0.0, token_bucket_.remainingTokens()));
  }
  uint64_t resetSeconds() const override {
    return static_cast<uint64_t>(
        std::chrono::ceil<std::chrono::seconds>(token_bucket_.nextTokenAvailable()).count());
  }

private:
  double requiredThreshold(double factor, uint64_t to_consume) const;

  AtomicTokenBucketImpl token_bucket_;
  const uint64_t tokens_per_fill_;
  const std::chrono::milliseconds fill_interval_;
  const bool shadow_mode_{false};
  const bool preserve_one_request_;
};
using RateLimitTokenBucketSharedPtr = std::shared_ptr<RateLimitTokenBucket>;

class LocalRateLimiterImpl : public Logger::Loggable<Logger::Id::local_rate_limit>,
                             public LocalRateLimiter {
public:
  LocalRateLimiterImpl(
      const std::chrono::milliseconds fill_interval, const uint64_t max_tokens,
      const uint64_t tokens_per_fill, Event::Dispatcher& dispatcher,
      const Protobuf::RepeatedPtrField<
          envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>& descriptors,
      bool always_consume_default_token_bucket = true,
      ShareProviderSharedPtr shared_provider = nullptr, const uint32_t lru_size = 20);
  ~LocalRateLimiterImpl() override;

  LocalRateLimiter::Result
  requestAllowed(absl::Span<const RateLimit::Descriptor> request_descriptors) override;

  // Evaluates all `request_descriptors` against matched descriptor buckets without consuming,
  // refilling, or mutating wildcard descriptor caches. Ignores the default token bucket, and
  // optionally populates per-descriptor statuses parallel to `request_descriptors`.
  LocalRateLimiter::Result
  peekDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors,
                  std::vector<RateLimit::DescriptorStatus>* statuses = nullptr) const;

  // Account for completed descriptor usage without enforcement. Usage beyond the remaining budget
  // overdraws the bucket. The default bucket is consumed only on the request path.
  void consumeDescriptors(absl::Span<const RateLimit::Descriptor> request_descriptors);

private:
  RateLimitTokenBucketSharedPtr getBucket(const RateLimit::Descriptor& descriptor);
  RateLimitTokenBucketConstSharedPtr
  findBucketForPeek(const RateLimit::Descriptor& descriptor) const;
  RateLimitTokenBucketSharedPtr default_token_bucket_;

  TimeSource& time_source_;
  RateLimit::LocalDescriptor::Map<RateLimitTokenBucketSharedPtr> descriptors_;

  DynamicDescriptorMap dynamic_descriptors_{};
  ShareProviderSharedPtr share_provider_;

  mutable Thread::ThreadSynchronizer synchronizer_; // Used for testing only.
  const bool always_consume_default_token_bucket_{};
  bool always_deny_default_{false};
  // If true, an exhausted shadow mode descriptor doesn't stop the evaluation of the remaining
  // descriptors and the default token bucket.
  const bool shadow_mode_no_short_circuit_{false};
};

class AlwaysDenyLocalRateLimiter : public LocalRateLimiter {
public:
  LocalRateLimiter::Result requestAllowed(absl::Span<const RateLimit::Descriptor>) override {
    return {false, nullptr};
  }
};

} // namespace LocalRateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
