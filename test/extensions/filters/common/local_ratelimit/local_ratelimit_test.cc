#include "envoy/common/time.h"

#include "source/common/singleton/manager_impl.h"
#include "source/extensions/filters/common/local_ratelimit/local_ratelimit_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/cluster_priority_set.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace LocalRateLimit {

class WrapperedProvider {
public:
  WrapperedProvider(ShareProviderSharedPtr provider) : provider_(provider) {}

  uint32_t tokensPerFill(uint32_t origin_tokens_per_fill) const {
    return std::ceil(origin_tokens_per_fill * provider_->getTokensShareFactor());
  }

  ShareProviderSharedPtr provider_;
};

TEST(ShareProviderManagerTest, ShareProviderManagerTest) {
  NiceMock<Upstream::MockClusterManager> cm;
  NiceMock<Event::MockDispatcher> dispatcher;
  Singleton::ManagerImpl manager;

  NiceMock<Upstream::MockPrioritySet> priority_set;
  cm.local_cluster_name_ = "local_cluster";
  cm.initializeClusters({"local_cluster"}, {});

  const auto* mock_local_cluster = cm.active_clusters_.at("local_cluster").get();

  // The share is computed from the hosts in the priority set. The membership_total gauge is never
  // set here, so this also covers a stats matcher that drops it.
  auto set_hosts = [&priority_set](size_t num) {
    priority_set.getMockHostSet(0)->hosts_.assign(num,
                                                  std::make_shared<NiceMock<Upstream::MockHost>>());
  };

  EXPECT_CALL(*mock_local_cluster, prioritySet()).WillRepeatedly(ReturnRef(priority_set));
  EXPECT_CALL(priority_set, addMemberUpdateCb(_));

  // Set the number of hosts to 2.
  set_hosts(2);

  ShareProviderManagerSharedPtr share_provider_manager =
      ShareProviderManager::singleton(dispatcher, cm, manager);
  EXPECT_NE(share_provider_manager, nullptr);

  auto provider = std::make_shared<WrapperedProvider>(
      share_provider_manager->getShareProvider(ProtoLocalClusterRateLimit()));

  EXPECT_EQ(1, provider->tokensPerFill(1)); // At least 1 token per fill.
  EXPECT_EQ(1, provider->tokensPerFill(2));
  EXPECT_EQ(2, provider->tokensPerFill(4));
  EXPECT_EQ(4, provider->tokensPerFill(8));

  // Set the number of hosts to 4.
  set_hosts(4);
  priority_set.runUpdateCallbacks(0, {}, {});

  EXPECT_EQ(1, provider->tokensPerFill(1)); // At least 1 token per fill.
  EXPECT_EQ(1, provider->tokensPerFill(4));
  EXPECT_EQ(2, provider->tokensPerFill(8));
  EXPECT_EQ(4, provider->tokensPerFill(16));

  // Set the number of hosts to 0.
  set_hosts(0);
  priority_set.runUpdateCallbacks(0, {}, {});

  EXPECT_EQ(1, provider->tokensPerFill(1)); // At least 1 token per fill.
  EXPECT_EQ(2, provider->tokensPerFill(2));
  EXPECT_EQ(4, provider->tokensPerFill(4));
  EXPECT_EQ(8, provider->tokensPerFill(8));

  // Set the number of hosts to 1.
  set_hosts(1);
  priority_set.runUpdateCallbacks(0, {}, {});

  EXPECT_EQ(1, provider->tokensPerFill(1)); // At least 1 token per fill.
  EXPECT_EQ(2, provider->tokensPerFill(2));
  EXPECT_EQ(4, provider->tokensPerFill(4));
  EXPECT_EQ(8, provider->tokensPerFill(8));

  // Destroy the share provider manager.
  // This is used to ensure the share provider is still safe to use even
  // the share provider manager is destroyed. But note this should never
  // happen in real production because the share provider manager should
  // have longer life cycle than the limiter.
  share_provider_manager.reset();

  // Set the number of hosts to 4 again.
  set_hosts(4);
  priority_set.runUpdateCallbacks(0, {}, {});

  // The provider should still work but the value should not change.
  EXPECT_EQ(1, provider->tokensPerFill(1)); // At least 1 token per fill.
  EXPECT_EQ(2, provider->tokensPerFill(2));
  EXPECT_EQ(4, provider->tokensPerFill(4));
  EXPECT_EQ(8, provider->tokensPerFill(8));
}

class MockShareProvider : public ShareProvider {
public:
  MockShareProvider() = default;
  MOCK_METHOD(double, getTokensShareFactor, (), (const));
};

class LocalRateLimiterImplTest : public testing::Test {
public:
  void initializeWithAtomicTokenBucket(const std::chrono::milliseconds fill_interval,
                                       const uint32_t max_tokens, const uint32_t tokens_per_fill,
                                       ShareProviderSharedPtr share_provider = nullptr) {
    rate_limiter_ =
        std::make_shared<LocalRateLimiterImpl>(fill_interval, max_tokens, tokens_per_fill,
                                               dispatcher_, descriptors_, true, share_provider);
  }

  Envoy::Protobuf::RepeatedPtrField<
      envoy::extensions::common::ratelimit::v3::LocalRateLimitDescriptor>
      descriptors_;

  std::vector<Envoy::RateLimit::Descriptor> route_descriptors_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  std::shared_ptr<LocalRateLimiterImpl> rate_limiter_;
};

// Make sure we fail with a fill rate this is too fast.
TEST_F(LocalRateLimiterImplTest, TooFastFillRate) {
  EXPECT_THROW_WITH_MESSAGE(
      LocalRateLimiterImpl(std::chrono::milliseconds(49), 100, 1, dispatcher_, descriptors_),
      EnvoyException, "local rate limit token bucket fill timer must be >= 50ms");
}

// Verify that max_tokens=0 skips the 50ms fill interval validation since fill is irrelevant.
TEST_F(LocalRateLimiterImplTest, ZeroMaxTokensSkipsFillIntervalCheck) {
  VERBOSE_EXPECT_NO_THROW(
      LocalRateLimiterImpl(std::chrono::milliseconds(10), 0, 1, dispatcher_, descriptors_));
}

class LocalRateLimiterDescriptorImplTest : public LocalRateLimiterImplTest {
public:
  void initializeWithAtomicTokenBucketDescriptor(const std::chrono::milliseconds fill_interval,
                                                 const uint32_t max_tokens,
                                                 const uint32_t tokens_per_fill,
                                                 uint32_t lru_size = 20) {
    rate_limiter_ =
        std::make_shared<LocalRateLimiterImpl>(fill_interval, max_tokens, tokens_per_fill,
                                               dispatcher_, descriptors_, true, nullptr, lru_size);
  }

  static constexpr absl::string_view single_descriptor_config_yaml = R"(
  entries:
  - key: foo2
    value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
  )";

  static constexpr absl::string_view wildcard_descriptor_config_yaml = R"(
  entries:
  - key: user
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
  )";

  static constexpr absl::string_view multiple_wildcard_descriptor_config_yaml = R"(
  entries:
  - key: user
  - key: org
    value: test
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
  )";

  static constexpr absl::string_view multiple_descriptor_config_yaml = R"(
  entries:
  - key: hello
    value: world
  - key: foo
    value: bar
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
  )";

  // Default token bucket
  std::vector<RateLimit::Descriptor> descriptor_{{{{"foo2", "bar2"}}}};
  std::vector<RateLimit::Descriptor> descriptor2_{{{{"hello", "world"}, {"foo", "bar"}}}};
  std::vector<RateLimit::Descriptor> no_match_descriptor_{{{{"no_match", "no_match"}}}};
};

// Make sure error raised in case duplicate/replicated descriptors are found.
TEST_F(LocalRateLimiterImplTest, DuplicatedDynamicTokenBucketDescriptor) {
  TestUtility::loadFromYaml(
      fmt::format(LocalRateLimiterDescriptorImplTest::wildcard_descriptor_config_yaml, 2, 1, "60s"),
      *descriptors_.Add());
  TestUtility::loadFromYaml(
      fmt::format(LocalRateLimiterDescriptorImplTest::wildcard_descriptor_config_yaml, 2, 1, "60s"),
      *descriptors_.Add());

  EXPECT_THROW_WITH_MESSAGE(LocalRateLimiterImpl(std::chrono::milliseconds(60000), 2, 1,
                                                 dispatcher_, descriptors_, true, nullptr, 1),

                            EnvoyException,
                            "duplicate descriptor in the local rate descriptor: user=");
}

// Verify dynamic token bucket functionality with a single entry descriptor.
TEST_F(LocalRateLimiterDescriptorImplTest, DynamicTokenBuckets) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 20, 2, 1);

  std::vector<RateLimit::Descriptor> descriptors{{{{"user", "A"}}}};

  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);

  std::vector<RateLimit::Descriptor> descriptors2{{{{"user", "B"}}}};
  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors2).allowed);

  // this must not be rate-limited because it will be handled by default bucket which uses
  // max_tokens i.e 20
  std::vector<RateLimit::Descriptor> extra_entries_descriptor{{{{"user", "C"}, {"key", "value"}}}};
  EXPECT_TRUE(rate_limiter_->requestAllowed(extra_entries_descriptor).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(extra_entries_descriptor).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(extra_entries_descriptor).allowed);

  // this must not be rate-limited because it will be handled by default bucket which uses
  // max_tokens i.e 20
  std::vector<RateLimit::Descriptor> different_key_descriptor{{{{"notuser", "A"}}}};
  EXPECT_TRUE(rate_limiter_->requestAllowed(different_key_descriptor).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(different_key_descriptor).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(different_key_descriptor).allowed);
}

// Verify dynamic token bucket functionality with multiple entries descriptor.
TEST_F(LocalRateLimiterDescriptorImplTest, DynamicTokenBucketswildcardWithMultipleEntries) {
  TestUtility::loadFromYaml(fmt::format(multiple_wildcard_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 20, 2, 1);

  std::vector<RateLimit::Descriptor> descriptors{{{{"user", "A"}}}};
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 2 -> 2 tokens. This is to check if the tokens are not consumed
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);

  // same size entries but non-matching key for wildcard descriptor. Should not be rate-limited.
  std::vector<RateLimit::Descriptor> descriptors2{{{{"user", "A"}, {"key", "value"}}}};
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 2 -> 2 tokens. This is to check if the tokens are not consumed
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);

  // same size entries but non-wildcard key's values does not match. Should not be rate-limited.
  std::vector<RateLimit::Descriptor> descriptors3{{{{"user", "A"}, {"org", "not-test"}}}};
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors3).allowed);
  // Descriptor from 2 -> 2 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors3).allowed);
  // Descriptor from 2 -> 2 tokens. This is to check if the tokens are not consumed
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors3).allowed);

  // this must be rate-limited because non-wildcard key-value matches and wildcard key matches
  std::vector<RateLimit::Descriptor> descriptors4{{{{"user", "A"}, {"org", "test"}}}};
  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors4).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors4).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors4).allowed);
}

TEST_F(LocalRateLimiterDescriptorImplTest, DynamicTokenBucketsMixedRequestOrder) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 4, 2, 2);

  std::vector<RateLimit::Descriptor> descriptors{{{{"user", "A"}}}};
  std::vector<RateLimit::Descriptor> descriptors2{{{{"user", "B"}}}};

  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors2).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors2).allowed);
}

// Verify descriptor rate limit time with small fill interval is rejected.
TEST_F(LocalRateLimiterDescriptorImplTest, DescriptorRateLimitSmallFillInterval) {
  // Set fill interval to 10 milliseconds.
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 10, 10, "0.010s"),
                            *descriptors_.Add());

  EXPECT_THROW_WITH_MESSAGE(
      LocalRateLimiterImpl(std::chrono::milliseconds(59000), 2, 1, dispatcher_, descriptors_),
      EnvoyException, "local rate limit descriptor token bucket fill timer must be >= 50ms");
}

// Verify that max_tokens=0 always rejects for both default and per-descriptor token buckets.
TEST_F(LocalRateLimiterDescriptorImplTest, AlwaysRejectWithZeroMaxTokens) {
  // Default bucket: max_tokens=0 always rejects regardless of time advancing.
  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 0, 1);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // Per-descriptor bucket: max_tokens=0 always rejects regardless of time advancing.
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 0, 1, "0.1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 1, 1);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
}

// Verify that a descriptor with max_tokens=0 skips the 50ms fill interval validation.
TEST_F(LocalRateLimiterDescriptorImplTest, DescriptorZeroMaxTokensSkipsFillIntervalCheck) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 0, 1, "0.010s"),
                            *descriptors_.Add());
  VERBOSE_EXPECT_NO_THROW(
      LocalRateLimiterImpl(std::chrono::milliseconds(50), 1, 1, dispatcher_, descriptors_));
}

// Verify that a dynamic (wildcard) descriptor with max_tokens=0 always rejects.
TEST_F(LocalRateLimiterDescriptorImplTest, DynamicDescriptorAlwaysRejectWithZeroMaxTokens) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 0, 1, "0.1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 1, 1);

  std::vector<RateLimit::Descriptor> descriptors{{{{"user", "A"}}}};
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);

  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);

  // A different wildcard value also always rejects.
  std::vector<RateLimit::Descriptor> descriptors2{{{{"user", "B"}}}};
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors2).allowed);
}

TEST_F(LocalRateLimiterDescriptorImplTest, DuplicateDescriptor) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 1, 1, "0.1s"),
                            *descriptors_.Add());
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 1, 1, "0.1s"),
                            *descriptors_.Add());

  EXPECT_THROW_WITH_MESSAGE(
      LocalRateLimiterImpl(std::chrono::milliseconds(50), 1, 1, dispatcher_, descriptors_),
      EnvoyException, "duplicate descriptor in the local rate descriptor: foo2=bar2");
}

// Verify no exception for per route config without descriptors.
TEST_F(LocalRateLimiterDescriptorImplTest, DescriptorRateLimitNoExceptionWithoutDescriptor) {
  VERBOSE_EXPECT_NO_THROW(
      LocalRateLimiterImpl(std::chrono::milliseconds(59000), 2, 1, dispatcher_, descriptors_));
}

// Verify token bucket functionality with a single token.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucket) {
  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 1, 1);

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 1 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

// Verify token bucket functionality with max tokens and tokens per fill > 1.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketMultipleTokensPerFill) {
  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 2, 2);

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 1 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

// Verify token bucket functionality with max tokens and tokens per fill > 1 and
// share provider is used.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketMultipleTokensPerFillWithShareProvider) {
  auto share_provider = std::make_shared<MockShareProvider>();
  EXPECT_CALL(*share_provider, getTokensShareFactor()).WillRepeatedly([]() -> double {
    return 0.5;
  });

  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 2, 2, share_provider);

  // Every request will consume 1 / factor = 2 tokens.

  // The limiter will be initialized with max tokens and will be consumed at once.
  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

// Verify that a request is admitted when the shared cost is larger than the bucket, and that the
// request still consumes the full shared cost.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketPreservesRequestWithSmallShare) {
  auto share_provider = std::make_shared<MockShareProvider>();
  EXPECT_CALL(*share_provider, getTokensShareFactor())
      .WillRepeatedly(testing::Invoke([]() -> double { return 0.125; }));

  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 4, 4, share_provider);

  // Every request costs 1 / factor = 8 tokens. The request is admitted when the bucket holds
  // max_tokens = 4 tokens. Each member admits one request every 400ms, so 8 members admit 4
  // requests every 200ms, which is the configured rate.

  // 4 -> -4 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // -4 -> 0 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 4 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 4 -> -4 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketPreservesMultiTokenRequestWithSmallShare) {
  RateLimitTokenBucket token_bucket(4, 4, std::chrono::milliseconds(200), dispatcher_.timeSource(),
                                    false);

  // Every request costs 2 / factor = 16 tokens.

  // 4 -> -12 tokens
  EXPECT_TRUE(token_bucket.consume(0.125, 2));
  EXPECT_FALSE(token_bucket.consume(0.125, 2));

  // -12 -> 0 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(600));
  EXPECT_FALSE(token_bucket.consume(0.125, 2));

  // 0 -> 4 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 4 -> -12 tokens
  EXPECT_TRUE(token_bucket.consume(0.125, 2));
}

TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketRejectsRequestLargerThanUnsharedBucket) {
  RateLimitTokenBucket token_bucket(4, 4, std::chrono::milliseconds(200), dispatcher_.timeSource(),
                                    false);

  EXPECT_FALSE(token_bucket.consume(1.0, 5));
  EXPECT_FALSE(token_bucket.consume(0.125, 5));
}

TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketZeroMaxTokensRejectsWithSmallShare) {
  RateLimitTokenBucket token_bucket(0, 1, std::chrono::milliseconds(200), dispatcher_.timeSource(),
                                    false);

  EXPECT_FALSE(token_bucket.consume(0.125));

  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));

  EXPECT_FALSE(token_bucket.consume(0.125));
}

// Verify that remaining tokens are reported as 0 when the bucket is below zero.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketRemainingTokensBelowZero) {
  RateLimitTokenBucket token_bucket(4, 4, std::chrono::milliseconds(200), dispatcher_.timeSource(),
                                    false);

  // 4 -> -4 tokens
  EXPECT_TRUE(token_bucket.consume(0.125));
  EXPECT_EQ(token_bucket.remainingTokens(), 0);
}

TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketRejectsSmallShareWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.local_ratelimit_local_cluster_preserve_one_request", "false"}});
  auto share_provider = std::make_shared<MockShareProvider>();
  EXPECT_CALL(*share_provider, getTokensShareFactor())
      .WillRepeatedly(testing::Invoke([]() -> double { return 0.125; }));

  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 4, 4, share_provider);

  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketCachesGuardAtConstruction) {
  TestScopedRuntime scoped_runtime;
  const std::string guard =
      "envoy.reloadable_features.local_ratelimit_local_cluster_preserve_one_request";
  scoped_runtime.mergeValues({{guard, "true"}});
  RateLimitTokenBucket enabled_bucket(4, 4, std::chrono::milliseconds(200),
                                      dispatcher_.timeSource(), false);

  scoped_runtime.mergeValues({{guard, "false"}});
  RateLimitTokenBucket disabled_bucket(4, 4, std::chrono::milliseconds(200),
                                       dispatcher_.timeSource(), false);

  EXPECT_TRUE(enabled_bucket.consume(0.125));
  EXPECT_FALSE(enabled_bucket.consume(0.125));
  EXPECT_FALSE(disabled_bucket.consume(0.125));

  scoped_runtime.mergeValues({{guard, "true"}});
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(400));

  EXPECT_TRUE(enabled_bucket.consume(0.125));
  EXPECT_FALSE(disabled_bucket.consume(0.125));
}

// Verify token bucket functionality with max tokens > tokens per fill.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketMaxTokensGreaterThanTokensPerFill) {
  initializeWithAtomicTokenBucket(std::chrono::milliseconds(200), 2, 1, nullptr);

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(200));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);
}

// Verify token bucket status of max tokens, remaining tokens and remaining fill interval.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketStatus) {
  initializeWithAtomicTokenBucket(std::chrono::milliseconds(3000), 2, 2);

  // 2 -> 1 tokens
  auto rate_limit_result = rate_limiter_->requestAllowed(route_descriptors_);
  EXPECT_TRUE(rate_limit_result.allowed);

  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 1);

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1500));

  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 1);

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(route_descriptors_).allowed);

  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 0);

  // 0 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(3000));

  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 2);
}

TEST_F(LocalRateLimiterDescriptorImplTest, AtomicTokenBucketDescriptorBase) {

  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 1, 1, "0.1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 1, 1);

  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::DRAFT_VERSION_03;
  auto result = rate_limiter_->requestAllowed(descriptor_);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.x_ratelimit_option, envoy::config::route::v3::RateLimit::DRAFT_VERSION_03);

  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::OFF;
  result = rate_limiter_->requestAllowed(descriptor_);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.x_ratelimit_option, envoy::config::route::v3::RateLimit::OFF);

  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::UNSPECIFIED;
  result = rate_limiter_->requestAllowed(descriptor_);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.x_ratelimit_option, envoy::config::route::v3::RateLimit::UNSPECIFIED);
}

TEST_F(LocalRateLimiterDescriptorImplTest, AtomicTokenBucketDescriptor) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 1, 1, "0.1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 1, 1);

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(100));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // 0 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(100));

  // 1 -> 1 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(100));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
}

// Verify token bucket functionality with request per unit > 1.
TEST_F(LocalRateLimiterDescriptorImplTest, AtomicTokenBucketMultipleTokensPerFillDescriptor) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "0.1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 2, 2);

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // 0 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(100));

  // 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // 1 -> 2 tokens
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(50));

  // 2 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
}

class MockRateLimitTimeSource : public TimeSource {
public:
  MOCK_METHOD(SystemTime, systemTime, (), (override));
  MOCK_METHOD(MonotonicTime, monotonicTime, (), (override));
};

TEST(RateLimitTokenBucketTest, OverdraftChargesFullCostBeyondRemainingTokens) {
  testing::StrictMock<MockRateLimitTimeSource> time_source;
  const MonotonicTime start(std::chrono::seconds(10));
  testing::InSequence sequence;
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  RateLimitTokenBucket bucket(3, 1, std::chrono::milliseconds(1000), time_source, false);

  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  EXPECT_FALSE(bucket.consume(1.0, 5));
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  EXPECT_TRUE(bucket.consume(1.0, 5, /*overdraft=*/true));

  // Two tokens are owed, so the bucket stays empty until three seconds of refill.
  EXPECT_CALL(time_source, monotonicTime()).WillRepeatedly(Return(start + std::chrono::seconds(2)));
  EXPECT_EQ(0, bucket.remainingTokens());
  EXPECT_FALSE(bucket.consume());
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start + std::chrono::seconds(3)));
  EXPECT_TRUE(bucket.consume());
}

TEST(RateLimitTokenBucketTest, OverdraftDebtIsCappedAtMaxTokens) {
  testing::StrictMock<MockRateLimitTimeSource> time_source;
  const MonotonicTime start(std::chrono::seconds(10));
  testing::InSequence sequence;
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  RateLimitTokenBucket bucket(2, 1, std::chrono::milliseconds(1000), time_source, false);

  // A cost far beyond the bucket overdraws it by only max_tokens.
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  EXPECT_TRUE(bucket.consume(1.0, 1000, /*overdraft=*/true));
  // At the cap, further overdrafts add no debt.
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start));
  EXPECT_FALSE(bucket.consume(1.0, 1, /*overdraft=*/true));

  // Two tokens are owed, so the bucket recovers after three seconds instead of ~1000.
  EXPECT_CALL(time_source, monotonicTime()).WillRepeatedly(Return(start + std::chrono::seconds(2)));
  EXPECT_EQ(0, bucket.remainingTokens());
  EXPECT_FALSE(bucket.consume());
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(start + std::chrono::seconds(3)));
  EXPECT_TRUE(bucket.consume());
}

TEST(RateLimitTokenBucketTest, OverdraftKeepsFullCostAfterInterleavedDrain) {
  testing::StrictMock<MockRateLimitTimeSource> time_source;
  const MonotonicTime earlier(std::chrono::seconds(10));
  const MonotonicTime later = earlier + std::chrono::seconds(1);
  testing::InSequence sequence;
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(earlier));
  RateLimitTokenBucket bucket(2, 1, std::chrono::milliseconds(1000), time_source, false);

  // Drain at a later time before returning this caller's earlier time sample.
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(testing::Invoke([&]() {
    EXPECT_TRUE(bucket.consume(1.0, 2));
    return earlier;
  }));
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(later));
  EXPECT_TRUE(bucket.consume(1.0, 1, /*overdraft=*/true));

  // The delayed charge is not lost or refunded: the bucket owes one token beyond the drain.
  EXPECT_CALL(time_source, monotonicTime()).WillRepeatedly(Return(later + std::chrono::seconds(1)));
  EXPECT_EQ(0, bucket.remainingTokens());
  EXPECT_FALSE(bucket.consume());
  EXPECT_CALL(time_source, monotonicTime()).WillOnce(Return(later + std::chrono::seconds(2)));
  EXPECT_TRUE(bucket.consume());
}

class CompletedUsageTest : public Event::TestUsingSimulatedTime,
                           public LocalRateLimiterDescriptorImplTest {};

TEST_F(CompletedUsageTest, CompletedUsageConsumesAllMatchingBuckets) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 1, "1000s"),
                            *descriptors_.Add());
  TestUtility::loadFromYaml(fmt::format(multiple_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000000), 10, 1);
  std::vector<RateLimit::Descriptor> descriptors{descriptor_[0], descriptor2_[0]};
  descriptors[0].hits_addend_ = 3;
  descriptors[1].hits_addend_ = 3;
  rate_limiter_->consumeDescriptors(descriptors);
  // Over-budget usage overdraws the first bucket without skipping the second.
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
  auto result = rate_limiter_->requestAllowed(descriptor2_);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(1, result.token_bucket_context->remainingTokens());
}

TEST_F(CompletedUsageTest, CompletedUsageDoesNotConsumeDefaultBucket) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000000), 1, 1);
  rate_limiter_->consumeDescriptors({});
  std::vector<RateLimit::Descriptor> unmatched{{{{"unknown", "value"}}}};
  rate_limiter_->consumeDescriptors(unmatched);
  rate_limiter_->consumeDescriptors(descriptor_);
  EXPECT_TRUE(rate_limiter_->requestAllowed({}).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed({}).allowed);
}

TEST_F(CompletedUsageTest, CompletedUsageSupportsRefundsAndZeroCost) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000000), 10, 1);
  auto descriptors = descriptor_;
  descriptors[0].hits_addend_ = 4;
  rate_limiter_->consumeDescriptors(descriptors);
  descriptors[0].hits_addend_ = 0;
  rate_limiter_->consumeDescriptors(descriptors);
  descriptors[0].hits_addend_ = 2;
  descriptors[0].is_negative_hits_ = true;
  rate_limiter_->consumeDescriptors(descriptors);
  auto result = rate_limiter_->requestAllowed(descriptor_);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(2, result.token_bucket_context->remainingTokens());
}

TEST_F(CompletedUsageTest, CompletedUsageSupportsWildcardDescriptorsAndSharing) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  auto share_provider = std::make_shared<testing::StrictMock<MockShareProvider>>();
  EXPECT_CALL(*share_provider, getTokensShareFactor()).WillRepeatedly(Return(0.5));
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(1000000), 100, 1, dispatcher_, descriptors_, false, share_provider);
  std::vector<RateLimit::Descriptor> descriptors{{{{"user", "alice"}}}};
  descriptors[0].hits_addend_ = 2;
  rate_limiter_->consumeDescriptors(descriptors);
  // At share factor 0.5, two usage units consume four tokens.
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);
  descriptors[0].hits_addend_ = 0;
  descriptors[0].is_negative_hits_ = true;
  auto result = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(1, result.token_bucket_context->remainingTokens());
  descriptors[0].entries_[0].value_ = "bob";
  descriptors[0].is_negative_hits_ = false;
  descriptors[0].hits_addend_ = 1;
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
}

TEST_F(CompletedUsageTest, CompletionValuesCanEvictRequestBuckets) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000000), 100, 1, 1);
  std::vector<RateLimit::Descriptor> alice{{{{"user", "alice"}}}};
  const auto original_alice = rate_limiter_->requestAllowed(alice);
  ASSERT_TRUE(original_alice.allowed);
  EXPECT_EQ(4, original_alice.token_bucket_context->remainingTokens());

  std::vector<RateLimit::Descriptor> bob{{{{"user", "bob"}}}};
  bob[0].hits_addend_ = 2;
  rate_limiter_->consumeDescriptors(bob);
  // Completion creates Bob's bucket, evicting Alice from the size-one cache.
  bob[0].hits_addend_ = 0;
  bob[0].is_negative_hits_ = true;
  auto bob_result = rate_limiter_->requestAllowed(bob);
  ASSERT_TRUE(bob_result.allowed);
  EXPECT_EQ(3, bob_result.token_bucket_context->remainingTokens());

  const auto recreated_alice = rate_limiter_->requestAllowed(alice);
  ASSERT_TRUE(recreated_alice.allowed);
  EXPECT_NE(original_alice.token_bucket_context, recreated_alice.token_bucket_context);
  EXPECT_EQ(4, recreated_alice.token_bucket_context->remainingTokens());
}

TEST_F(CompletedUsageTest, CompletionRefreshesWildcardLruAndSharesRequestBudget) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000000), 100, 1, 2);
  std::vector<RateLimit::Descriptor> alice{{{{"user", "alice"}}}};
  std::vector<RateLimit::Descriptor> bob{{{{"user", "bob"}}}};
  std::vector<RateLimit::Descriptor> charlie{{{{"user", "charlie"}}}};
  const auto original_alice = rate_limiter_->requestAllowed(alice);
  const auto original_bob = rate_limiter_->requestAllowed(bob);
  ASSERT_TRUE(original_alice.allowed);
  ASSERT_TRUE(original_bob.allowed);

  // The cache is full. Completion charges Alice's existing bucket and makes it most recent.
  auto completed_alice = alice;
  completed_alice[0].hits_addend_ = 3;
  rate_limiter_->consumeDescriptors(completed_alice);
  EXPECT_EQ(1, original_alice.token_bucket_context->remainingTokens());
  EXPECT_EQ(4, original_bob.token_bucket_context->remainingTokens());

  EXPECT_TRUE(rate_limiter_->requestAllowed(charlie).allowed);
  const auto final_alice = rate_limiter_->requestAllowed(alice);
  ASSERT_TRUE(final_alice.allowed);
  EXPECT_EQ(original_alice.token_bucket_context, final_alice.token_bucket_context);
  EXPECT_EQ(0, final_alice.token_bucket_context->remainingTokens());
  EXPECT_FALSE(rate_limiter_->requestAllowed(alice).allowed);

  // Charlie evicted Bob, so Bob's next request receives a fresh budget.
  const auto recreated_bob = rate_limiter_->requestAllowed(bob);
  ASSERT_TRUE(recreated_bob.allowed);
  EXPECT_NE(original_bob.token_bucket_context, recreated_bob.token_bucket_context);
  EXPECT_EQ(4, recreated_bob.token_bucket_context->remainingTokens());
}

TEST_F(CompletedUsageTest, RefundsRetainExistingUnscaledSharingBehavior) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 1, "1000s"),
                            *descriptors_.Add());
  auto share_provider = std::make_shared<testing::StrictMock<MockShareProvider>>();
  EXPECT_CALL(*share_provider, getTokensShareFactor()).WillRepeatedly(Return(0.5));
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(1000000), 100, 1, dispatcher_, descriptors_, false, share_provider);
  auto descriptors = descriptor_;
  descriptors[0].hits_addend_ = 2;
  rate_limiter_->consumeDescriptors(descriptors); // Charge 2 / 0.5 = 4 tokens.
  descriptors[0].is_negative_hits_ = true;
  rate_limiter_->consumeDescriptors(descriptors); // Refund 2 unscaled tokens.
  descriptors[0].hits_addend_ = 0;
  const auto result = rate_limiter_->requestAllowed(descriptors);
  ASSERT_TRUE(result.allowed);
  EXPECT_EQ(3, result.token_bucket_context->remainingTokens());
}

// Verify token bucket functionality with multiple descriptors.
TEST_F(LocalRateLimiterDescriptorImplTest,
       AtomicTokenBucketDifferentDescriptorDifferentRateLimits) {
  TestUtility::loadFromYaml(fmt::format(multiple_descriptor_config_yaml, 1, 1, "1s"),
                            *descriptors_.Add());
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 1, 1, "2s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 3, 3);

  // 1 -> 0 tokens for descriptor_ and descriptor2_
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor2_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor2_).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // 0 -> 1 tokens for descriptor2_
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));

  // 1 -> 0 tokens for descriptor2_ and 0 only for descriptor_
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor2_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor2_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
}

// Verify token bucket functionality with multiple descriptors sorted.
TEST_F(LocalRateLimiterDescriptorImplTest,
       AtomicTokenBucketDifferentDescriptorDifferentRateLimitsSorted) {
  TestUtility::loadFromYaml(fmt::format(multiple_descriptor_config_yaml, 1, 1, "1s"),
                            *descriptors_.Add());
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(50), 3, 3);

  std::vector<RateLimit::Descriptor> descriptors{{{{"hello", "world"}, {"foo", "bar"}}},
                                                 {{{"foo2", "bar2"}}}};

  // Descriptors are sorted as descriptor2 < descriptor < global
  // Descriptor2 from 1 -> 0 tokens
  // Descriptor from 2 -> 1 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Request limited by descriptor2 and won't consume tokens from descriptor.
  // Descriptor2 from 0 -> 0 tokens
  // Descriptor from 1 -> 1 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptors).allowed);
  // Descriptor from 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  // Descriptor from 0 -> 0 tokens
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);
}

// Verify token bucket functionality with multiple descriptors.
TEST_F(LocalRateLimiterDescriptorImplTest,
       AtomicTokenBucketDifferentDescriptorDifferentRateLimitsDifferentStep) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 5, "2s"),
                            *descriptors_.Add());
  TestUtility::loadFromYaml(fmt::format(multiple_descriptor_config_yaml, 4, 4, "1s"),
                            *descriptors_.Add());

  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 8, 8);

  std::vector<RateLimit::Descriptor> descriptors;
  descriptors.push_back(descriptor_[0]);
  descriptors.push_back(descriptor2_[0]);
  descriptors[0].hits_addend_ = 2;
  descriptors[1].hits_addend_ = 3;

  // 5 -> 3 tokens for single_entry_descriptor_.
  // 4 -> 1 tokens for double_entry_descriptor_.
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);

  // 3 -> 1 tokens for single_entry_descriptor_. Note the single_entry_descriptor_ will
  // be consumed first because it has a lower fill rate.
  // double_entry_descriptor_ is not consumed because there is no enough tokens.
  auto result = rate_limiter_->requestAllowed(descriptors);
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.token_bucket_context->maxTokens(), 4); // double_entry_descriptor_.

  // single_entry_descriptor_ is also not consumed because there is no enough tokens.
  auto result2 = rate_limiter_->requestAllowed(descriptors);
  EXPECT_FALSE(result2.allowed);
  EXPECT_EQ(result2.token_bucket_context->maxTokens(), 5); // single_entry_descriptor_.

  // Now left 1 token for single_entry_descriptor_ and 1 token for double_entry_descriptor_.

  // 1 -> 3.5 tokens for single_entry_descriptor_.
  // 1 -> 4 tokens for double_entry_descriptor_.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));

  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptors).allowed);
}

// Verify token bucket status of max tokens, remaining tokens and remaining fill interval.
TEST_F(LocalRateLimiterDescriptorImplTest, AtomicTokenBucketDescriptorStatus) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "3s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 2, 2);

  // 2 -> 1 tokens
  auto rate_limit_result = rate_limiter_->requestAllowed(descriptor_);

  EXPECT_TRUE(rate_limit_result.allowed);

  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 1);

  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(500));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 0);

  // 0 -> 1 tokens. 1500ms passed and 1 token will be added.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));

  // 1 -> 0 tokens
  EXPECT_TRUE(rate_limiter_->requestAllowed(descriptor_).allowed);
  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 0);

  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(3000));

  // 0 -> 2 tokens
  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 2);
}

// Verify null default token bucket.
TEST_F(LocalRateLimiterDescriptorImplTest, NullDefaultTokenBucket) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "3s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(0), 0, 0);

  // 2 -> 1 tokens
  auto rate_limit_result = rate_limiter_->requestAllowed(descriptor_);

  EXPECT_TRUE(rate_limit_result.allowed);

  // Note that the route descriptors are not changed so we can reuse the same token bucket context.
  EXPECT_EQ(rate_limit_result.token_bucket_context->maxTokens(), 2);
  EXPECT_EQ(rate_limit_result.token_bucket_context->remainingTokens(), 1);

  // Not match any descriptor and default token bucket is null.
  auto no_match_result = rate_limiter_->requestAllowed(no_match_descriptor_);
  EXPECT_TRUE(no_match_result.allowed);
  EXPECT_FALSE(no_match_result.token_bucket_context);
}

// Verify is_negative refunds tokens back to the descriptor bucket, capped at max.
TEST_F(LocalRateLimiterDescriptorImplTest, IsNegativeRefundsTokens) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 5, "2s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 8, 8);

  // First consume 2 tokens normally.
  std::vector<RateLimit::Descriptor> descriptors;
  descriptors.push_back(descriptor_[0]);
  descriptors[0].hits_addend_ = 2;

  auto result = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.token_bucket_context->remainingTokens(), 3);

  // Now refund 1 token using is_negative.
  descriptors[0].hits_addend_ = 1;
  descriptors[0].is_negative_hits_ = true;

  result = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(result.allowed);
  // 3 + 1 (refund) = 4 tokens remaining. No tokens consumed when is_negative_hits is set.
  EXPECT_EQ(result.token_bucket_context->remainingTokens(), 4);
}

// Verify is_negative refund is capped at max bucket size.
TEST_F(LocalRateLimiterDescriptorImplTest, IsNegativeCappedAtMax) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 3, 3, "2s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 8, 8);

  // Start with 3 tokens in the descriptor bucket.
  // Refill 10 with is_negative => should cap at max (3), so 3 tokens remaining.
  std::vector<RateLimit::Descriptor> descriptors;
  descriptors.push_back(descriptor_[0]);
  descriptors[0].hits_addend_ = 10;
  descriptors[0].is_negative_hits_ = true;

  auto result = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(result.allowed);
  // Refill is capped at max bucket size (3), so tokens remain at 3.
  EXPECT_EQ(result.token_bucket_context->remainingTokens(), 3);
}

// Verify is_negative with hits_addend refills tokens without consuming.
TEST_F(LocalRateLimiterDescriptorImplTest, IsNegativeRefillsTokens) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 3, 3, "2s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 8, 8);

  // First consume 2 tokens normally to bring bucket to 1.
  std::vector<RateLimit::Descriptor> consume_descriptors;
  consume_descriptors.push_back(descriptor_[0]);
  consume_descriptors[0].hits_addend_ = 2;

  auto result = rate_limiter_->requestAllowed(consume_descriptors);
  EXPECT_TRUE(result.allowed);
  EXPECT_EQ(result.token_bucket_context->remainingTokens(), 1);

  // Now refill 1 token using is_negative. No tokens consumed.
  std::vector<RateLimit::Descriptor> refill_descriptors;
  refill_descriptors.push_back(descriptor_[0]);
  refill_descriptors[0].hits_addend_ = 1;
  refill_descriptors[0].is_negative_hits_ = true;

  result = rate_limiter_->requestAllowed(refill_descriptors);
  EXPECT_TRUE(result.allowed);
  // 1 + 1 (refill) = 2 tokens remaining.
  EXPECT_EQ(result.token_bucket_context->remainingTokens(), 2);
}

// A descriptor whose cost resolves to zero consumes nothing, and passes while the bucket holds what
// a cost of one needs.
TEST_F(LocalRateLimiterDescriptorImplTest, ZeroCostDescriptorChecksWithoutConsuming) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(1000), 10, 10);
  std::vector<RateLimit::Descriptor> probe = descriptor_;
  probe[0].hits_addend_ = 0;
  std::vector<RateLimit::Descriptor> cost_two = descriptor_;
  cost_two[0].hits_addend_ = 2;

  // A full bucket admits the zero cost twice and still holds both tokens.
  EXPECT_TRUE(rate_limiter_->requestAllowed(probe).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(probe).allowed);
  EXPECT_TRUE(rate_limiter_->requestAllowed(cost_two).allowed);

  // An empty bucket denies the zero cost, as it denies a cost of one.
  auto result = rate_limiter_->requestAllowed(probe);
  EXPECT_FALSE(result.allowed);
  ASSERT_NE(nullptr, result.token_bucket_context);
  EXPECT_EQ(0, result.token_bucket_context->remainingTokens());
  EXPECT_FALSE(rate_limiter_->requestAllowed(descriptor_).allowed);

  // The refill admits it again.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::milliseconds(1000));
  result = rate_limiter_->requestAllowed(probe);
  EXPECT_TRUE(result.allowed);
  ASSERT_NE(nullptr, result.token_bucket_context);
  EXPECT_EQ(2, result.token_bucket_context->remainingTokens());
}

// With local cluster sharing, a zero cost needs what a shared cost of one needs.
TEST(RateLimitTokenBucketTest, ZeroCostUsesSharedThresholdOfOne) {
  testing::NiceMock<MockRateLimitTimeSource> time_source;
  MonotonicTime now(std::chrono::seconds(10));
  ON_CALL(time_source, monotonicTime()).WillByDefault(testing::ReturnPointee(&now));
  // 4 tokens, refilled at 16 tokens a second, a power of two that keeps every token count exact.
  RateLimitTokenBucket bucket(4, 4, std::chrono::milliseconds(250), time_source, false);

  // A shared cost of one is 2 tokens, so 4 -> 0 tokens after two requests.
  EXPECT_TRUE(bucket.consume(0.5, 0));
  EXPECT_TRUE(bucket.consume(0.5));
  EXPECT_TRUE(bucket.consume(0.5, 0));
  EXPECT_TRUE(bucket.consume(0.5));
  EXPECT_FALSE(bucket.consume(0.5, 0));

  // 0 -> 1 token is still short of the shared cost of one, and 2 tokens are not.
  now += std::chrono::microseconds(62500);
  EXPECT_FALSE(bucket.consume(0.5, 0));
  now += std::chrono::microseconds(62500);
  EXPECT_TRUE(bucket.consume(0.5, 0));

  // A shared cost of one larger than the bucket passes when the bucket holds max_tokens.
  RateLimitTokenBucket small_share_bucket(4, 4, std::chrono::milliseconds(250), time_source, false);
  EXPECT_TRUE(small_share_bucket.consume(0.125, 0));
  EXPECT_TRUE(small_share_bucket.consume(0.125));
  EXPECT_FALSE(small_share_bucket.consume(0.125, 0));
}

// A bucket with no tokens rejects a zero cost, as it rejects every other cost.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketZeroMaxTokensRejectsZeroCost) {
  RateLimitTokenBucket token_bucket(0, 1, std::chrono::milliseconds(200), dispatcher_.timeSource(),
                                    false);
  EXPECT_FALSE(token_bucket.consume(1.0, 0));
  EXPECT_FALSE(token_bucket.consume(0.125, 0));
}

// The completion charge of a zero cost stays a no-op that consumes nothing.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketZeroCostOverdraftConsumesNothing) {
  RateLimitTokenBucket token_bucket(2, 2, std::chrono::milliseconds(1000), dispatcher_.timeSource(),
                                    false);

  EXPECT_TRUE(token_bucket.consume(1.0, 0, /*overdraft=*/true));
  EXPECT_EQ(2, token_bucket.remainingTokens());
  EXPECT_TRUE(token_bucket.consume(1.0, 2));
  // An empty bucket owes nothing for a zero charge, so the charge still passes.
  EXPECT_TRUE(token_bucket.consume(1.0, 0, /*overdraft=*/true));
  EXPECT_FALSE(token_bucket.consume(1.0, 0));
}

// A matched zero cost with always_consume_default_token_bucket false charges no bucket, so the
// default bucket is not a backstop for it.
TEST_F(LocalRateLimiterDescriptorImplTest, ZeroCostSkipsDefaultBucketWhenNotAlwaysConsumed) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 2, "1s"),
                            *descriptors_.Add());
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(std::chrono::milliseconds(1000), 1, 1,
                                                         dispatcher_, descriptors_, false);
  std::vector<RateLimit::Descriptor> probe = descriptor_;
  probe[0].hits_addend_ = 0;
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(rate_limiter_->requestAllowed(probe).allowed);
  }
  // The default bucket still holds its token.
  EXPECT_TRUE(rate_limiter_->requestAllowed(no_match_descriptor_).allowed);
  EXPECT_FALSE(rate_limiter_->requestAllowed(no_match_descriptor_).allowed);
}

// The guard is read on every zero cost, so turning it off reaches a bucket that already exists.
TEST_F(LocalRateLimiterImplTest, AtomicTokenBucketZeroCostFollowsGuard) {
  TestScopedRuntime scoped_runtime;
  const std::string guard = "envoy.reloadable_features.local_ratelimit_zero_cost_probe";
  RateLimitTokenBucket token_bucket(2, 2, std::chrono::milliseconds(1000), dispatcher_.timeSource(),
                                    false);
  EXPECT_TRUE(token_bucket.consume(1.0, 0));

  scoped_runtime.mergeValues({{guard, "false"}});
  EXPECT_FALSE(token_bucket.consume(1.0, 0));
  EXPECT_EQ(2, token_bucket.remainingTokens());

  scoped_runtime.mergeValues({{guard, "true"}});
  EXPECT_TRUE(token_bucket.consume(1.0, 0));
}

// Verify shadow mode descriptor failure does not short-circuit enforced descriptor check.
TEST_F(LocalRateLimiterDescriptorImplTest, ShadowDescriptorDoesNotShortCircuitEnforcedDescriptor) {
  static constexpr absl::string_view shadow_descriptor_yaml = R"(
  entries:
  - key: gate
    value: shadow
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 1000s
  shadow_mode: true
  )";
  static constexpr absl::string_view enforced_descriptor_yaml = R"(
  entries:
  - key: gate
    value: enforced
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 2
    fill_interval: 100s
  )";

  TestUtility::loadFromYaml(std::string(shadow_descriptor_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(enforced_descriptor_yaml), *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(100000), 1000, 1000);

  std::vector<RateLimit::Descriptor> descriptors{
      {{{"gate", "shadow"}}},
      {{{"gate", "enforced"}}},
  };

  // Request 1: shadow (1 -> 0), enforced (2 -> 1). Allowed.
  auto res1 = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(res1.allowed);

  // Request 2: shadow bucket exhausted (0 tokens), but enforced bucket still has tokens (1 -> 0).
  // Request should return not allowed (so shadow stats get captured), but enforced bucket must be
  // consumed!
  auto res2 = rate_limiter_->requestAllowed(descriptors);
  EXPECT_FALSE(res2.allowed);
  EXPECT_TRUE(res2.token_bucket_context->shadowMode());

  // Request 3: shadow bucket empty (0 tokens), enforced bucket empty (0 tokens).
  // Because enforced bucket is empty, requestAllowed must report allowed = false with enforced
  // (non-shadow) bucket!
  auto res3 = rate_limiter_->requestAllowed(descriptors);
  EXPECT_FALSE(res3.allowed);
  EXPECT_FALSE(res3.token_bucket_context->shadowMode());
}

TEST_F(LocalRateLimiterDescriptorImplTest, ShadowDescriptorShortCircuitWithRuntimeGuardDisabled) {
  TestScopedRuntime runtime;
  runtime.mergeValues(
      {{"envoy.reloadable_features.local_ratelimit_shadow_mode_no_short_circuit", "false"}});

  static constexpr absl::string_view shadow_descriptor_yaml = R"(
  entries:
  - key: gate
    value: shadow
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 1000s
  shadow_mode: true
  )";
  static constexpr absl::string_view enforced_descriptor_yaml = R"(
  entries:
  - key: gate
    value: enforced
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 2
    fill_interval: 100s
  )";

  TestUtility::loadFromYaml(std::string(shadow_descriptor_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(enforced_descriptor_yaml), *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(100000), 1000, 1000);

  std::vector<RateLimit::Descriptor> descriptors{
      {{{"gate", "shadow"}}},
      {{{"gate", "enforced"}}},
  };

  // Request 1: shadow (1 -> 0), enforced (2 -> 1). Allowed.
  auto res1 = rate_limiter_->requestAllowed(descriptors);
  EXPECT_TRUE(res1.allowed);

  // Request 2 and 3: the exhausted shadow descriptor short-circuits the evaluation, so the
  // enforced descriptor is never consumed and the shadow bucket is always returned.
  for (int i = 0; i < 2; i++) {
    auto res = rate_limiter_->requestAllowed(descriptors);
    EXPECT_FALSE(res.allowed);
    EXPECT_TRUE(res.token_bucket_context->shadowMode());
  }
}

// The share provider manager releases its cluster membership callback handle inline when it is
// destroyed on the main thread, which also covers destruction during main dispatcher teardown where
// a post would never run, and posts the handle to the main thread otherwise.
TEST(ShareProviderManagerTest, ReleasesCallbackHandleOnMainThread) {
  NiceMock<Upstream::MockClusterManager> cm;
  NiceMock<Event::MockDispatcher> dispatcher;
  Singleton::ManagerImpl manager;

  NiceMock<Upstream::MockPrioritySet> priority_set;
  cm.local_cluster_name_ = "local_cluster";
  cm.initializeClusters({"local_cluster"}, {});

  const auto* mock_local_cluster = cm.active_clusters_.at("local_cluster").get();
  EXPECT_CALL(*mock_local_cluster, prioritySet()).WillRepeatedly(ReturnRef(priority_set));

  // Destroyed on the main thread: nothing is posted.
  {
    ShareProviderManagerSharedPtr share_provider_manager =
        ShareProviderManager::singleton(dispatcher, cm, manager);
    ASSERT_NE(share_provider_manager, nullptr);
    EXPECT_CALL(dispatcher, post(_)).Times(0);
  }
  testing::Mock::VerifyAndClearExpectations(&dispatcher);

  // Destroyed off the main thread: the handle is posted to the main dispatcher.
  {
    ShareProviderManagerSharedPtr share_provider_manager =
        ShareProviderManager::singleton(dispatcher, cm, manager);
    ASSERT_NE(share_provider_manager, nullptr);
    EXPECT_CALL(dispatcher, isThreadSafe()).WillOnce(Return(false));
    EXPECT_CALL(dispatcher, post(_)).WillOnce([](Event::PostCb callback) { callback(); });
  }
}

class PeekAndStatusTest : public Event::TestUsingSimulatedTime,
                          public LocalRateLimiterDescriptorImplTest {};

TEST_F(PeekAndStatusTest, PeekDescriptorsEvaluatesAllWithoutMutatingAndPopulatesStatuses) {
  static constexpr absl::string_view enforced_exhausted_yaml = R"(
  entries:
  - key: target
    value: m1
  token_bucket:
    max_tokens: 10
    tokens_per_fill: 2
    fill_interval: 60s
  )";
  static constexpr absl::string_view enforced_ok_subsecond_yaml = R"(
  entries:
  - key: target
    value: m2
  token_bucket:
    max_tokens: 4
    tokens_per_fill: 4
    fill_interval: 0.25s
  )";
  static constexpr absl::string_view shadow_exhausted_yaml = R"(
  entries:
  - key: target
    value: m3
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 100s
  shadow_mode: true
  )";

  TestUtility::loadFromYaml(std::string(enforced_exhausted_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(enforced_ok_subsecond_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(shadow_exhausted_yaml), *descriptors_.Add());
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(0), 0, 0, dispatcher_, descriptors_,
      /*always_consume_default_token_bucket=*/false);

  // Drain m1 (10 tokens) and m3 (1 token) via consumeDescriptors.
  std::vector<RateLimit::Descriptor> drain{{{{"target", "m1"}}}, {{{"target", "m3"}}}};
  drain[0].hits_addend_ = 10;
  rate_limiter_->consumeDescriptors(drain);

  std::vector<RateLimit::Descriptor> peek_req{
      {{{"target", "m1"}}},
      {{{"target", "m2"}}},
      {{{"target", "m3"}}},
      {{{"target", "unmatched"}}},
  };
  // Include a negative-hits descriptor on m1 to verify peek neither refills nor rate-limits it.
  RateLimit::Descriptor refund_desc{{{"target", "m1"}}};
  refund_desc.hits_addend_ = 1;
  refund_desc.is_negative_hits_ = true;
  peek_req.push_back(refund_desc);

  // Drain 2 from m2 first so 2 remain, then peek cost 4 -> needs 2 more tokens at 16 tokens/sec =
  // 125ms wait.
  RateLimit::Descriptor partial_short_desc{{{"target", "m2"}}};
  std::vector<RateLimit::Descriptor> drain_m2{{{{"target", "m2"}}}};
  drain_m2[0].hits_addend_ = 2;
  rate_limiter_->consumeDescriptors(drain_m2);
  partial_short_desc.hits_addend_ = 4;
  peek_req.push_back(partial_short_desc);

  // Cost exceeding max_tokens (10 > 4) can never fit -> OverLimit with nullopt
  // duration_until_reset.
  RateLimit::Descriptor oversize_desc{{{"target", "m2"}}};
  oversize_desc.hits_addend_ = 10;
  peek_req.push_back(oversize_desc);

  // Peek twice in a row: results and remaining tokens must be identical (zero mutation).
  for (int iter = 0; iter < 2; ++iter) {
    std::vector<RateLimit::DescriptorStatus> statuses;
    auto res = rate_limiter_->peekDescriptors(peek_req, &statuses);
    EXPECT_FALSE(res.allowed);
    ASSERT_EQ(statuses.size(), peek_req.size());

    // [0] m1: exhausted enforced -> OverLimit, current_limit reports tokens_per_fill (2 / 60s),
    // 0 remaining, 30000ms reset for 1 token at 2 tokens / 60s.
    EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
    EXPECT_FALSE(statuses[0].shadow_over_limit);
    ASSERT_TRUE(statuses[0].current_limit.has_value());
    EXPECT_EQ(statuses[0].current_limit->requests_per_unit_, 2);
    EXPECT_EQ(statuses[0].current_limit->unit_, envoy::type::v3::SECOND);
    EXPECT_EQ(statuses[0].current_limit->unit_multiplier_, 60);
    EXPECT_EQ(statuses[0].limit_remaining, 0);
    EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(30000));

    // [1] m2 (cost 1): evaluated even after m1 failed! Ok, sub-second fill -> no current_limit,
    // 2 remaining, 0ms reset.
    EXPECT_EQ(statuses[1].code, RateLimit::DescriptorStatus::Code::Ok);
    EXPECT_FALSE(statuses[1].shadow_over_limit);
    EXPECT_FALSE(statuses[1].current_limit.has_value());
    EXPECT_EQ(statuses[1].limit_remaining, 2);
    EXPECT_EQ(statuses[1].duration_until_reset, std::chrono::milliseconds(0));

    // [2] m3: exhausted shadow -> code Ok + shadow_over_limit = true.
    EXPECT_EQ(statuses[2].code, RateLimit::DescriptorStatus::Code::Ok);
    EXPECT_TRUE(statuses[2].shadow_over_limit);
    EXPECT_EQ(statuses[2].limit_remaining, 0);
    EXPECT_EQ(statuses[2].duration_until_reset, std::chrono::milliseconds(100000));

    // [3] unmatched -> Unknown.
    EXPECT_EQ(statuses[3].code, RateLimit::DescriptorStatus::Code::Unknown);
    EXPECT_FALSE(statuses[3].limit_remaining.has_value());

    // [4] refund on m1 -> Ok in peek mode, and m1 remains at 0 tokens (not refilled!).
    EXPECT_EQ(statuses[4].code, RateLimit::DescriptorStatus::Code::Ok);
    EXPECT_EQ(statuses[4].limit_remaining, 0);

    // [5] m2 with hits_addend=4 while 2 tokens remain -> OverLimit with multi-token wait (125ms).
    EXPECT_EQ(statuses[5].code, RateLimit::DescriptorStatus::Code::OverLimit);
    EXPECT_EQ(statuses[5].limit_remaining, 2);
    EXPECT_EQ(statuses[5].duration_until_reset, std::chrono::milliseconds(125));

    // [6] m2 with hits_addend=10 (> max_tokens=4) -> OverLimit with nullopt duration_until_reset.
    EXPECT_EQ(statuses[6].code, RateLimit::DescriptorStatus::Code::OverLimit);
    EXPECT_EQ(statuses[6].limit_remaining, 2);
    EXPECT_FALSE(statuses[6].duration_until_reset.has_value());
  }
}

TEST_F(PeekAndStatusTest, PeekDescriptorsIgnoresDefaultBucketAndHandlesShadowAndZeroMaxTokens) {
  static constexpr absl::string_view zero_max_yaml = R"(
  entries:
  - key: target
    value: zero
  token_bucket:
    max_tokens: 0
    tokens_per_fill: 1
    fill_interval: 0s
  )";
  static constexpr absl::string_view shadow_yaml = R"(
  entries:
  - key: target
    value: shadow
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 10s
  shadow_mode: true
  )";
  static constexpr absl::string_view ok_yaml = R"(
  entries:
  - key: target
    value: ok
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 2
    fill_interval: 10s
  )";

  TestUtility::loadFromYaml(std::string(zero_max_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(shadow_yaml), *descriptors_.Add());
  TestUtility::loadFromYaml(std::string(ok_yaml), *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(10000), 1, 1);

  // max_tokens=0 descriptor always fails peek and has nullopt current_limit & duration_until_reset.
  std::vector<RateLimit::DescriptorStatus> zero_statuses;
  std::vector<RateLimit::Descriptor> zero_req{{{{"target", "zero"}}}};
  zero_req[0].hits_addend_ = 0;
  auto zero_res = rate_limiter_->peekDescriptors(zero_req, &zero_statuses);
  EXPECT_FALSE(zero_res.allowed);
  ASSERT_EQ(zero_statuses.size(), 1);
  EXPECT_EQ(zero_statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_FALSE(zero_statuses[0].current_limit.has_value());
  EXPECT_FALSE(zero_statuses[0].duration_until_reset.has_value());

  // Shadow-only failure returns allowed=false with shadowMode()=true.
  std::vector<RateLimit::Descriptor> shadow_req{{{{"target", "shadow"}}}};
  rate_limiter_->consumeDescriptors(shadow_req);
  auto shadow_res = rate_limiter_->peekDescriptors(shadow_req);
  EXPECT_FALSE(shadow_res.allowed);
  ASSERT_NE(shadow_res.token_bucket_context, nullptr);
  EXPECT_TRUE(shadow_res.token_bucket_context->shadowMode());

  // Drain default bucket via requestAllowed on an unmatched descriptor; PEEK ignores the exhausted
  // default bucket for both matched and unmatched/empty descriptor sets.
  std::vector<RateLimit::Descriptor> unmatched{{{{"target", "none"}}}};
  EXPECT_TRUE(rate_limiter_->requestAllowed(unmatched).allowed);
  std::vector<RateLimit::Descriptor> ok_req{{{{"target", "ok"}}}};
  auto ok_res = rate_limiter_->peekDescriptors(ok_req);
  EXPECT_TRUE(ok_res.allowed);
  ASSERT_NE(ok_res.token_bucket_context, nullptr);
  EXPECT_EQ(ok_res.token_bucket_context->maxTokens(), 2);

  auto unmatched_res = rate_limiter_->peekDescriptors(unmatched);
  EXPECT_TRUE(unmatched_res.allowed);
  EXPECT_EQ(unmatched_res.token_bucket_context, nullptr);

  auto empty_res = rate_limiter_->peekDescriptors({});
  EXPECT_TRUE(empty_res.allowed);
  EXPECT_EQ(empty_res.token_bucket_context, nullptr);

  // Even an always-deny default bucket (fill_interval > 0, max_tokens == 0) is ignored in PEEK.
  LocalRateLimiterImpl always_deny_limiter(std::chrono::milliseconds(1000), 0, 1, dispatcher_,
                                           descriptors_,
                                           /*always_consume_default_token_bucket=*/true);
  auto allow_unmatched = always_deny_limiter.peekDescriptors(unmatched);
  EXPECT_TRUE(allow_unmatched.allowed);
  EXPECT_EQ(allow_unmatched.token_bucket_context, nullptr);
}

TEST_F(PeekAndStatusTest, PeekDescriptorsDoesNotMutateOrEvictWildcardCache) {
  TestUtility::loadFromYaml(fmt::format(wildcard_descriptor_config_yaml, 2, 1, "100s"),
                            *descriptors_.Add());
  initializeWithAtomicTokenBucketDescriptor(std::chrono::milliseconds(100000), 10, 1,
                                            /*lru_size=*/1);

  // Overdraw alice's bucket by 1 token (2 - 3 = -1 -> needs 200s to recover 1 token).
  std::vector<RateLimit::Descriptor> alice{{{{"user", "alice"}}}};
  alice[0].hits_addend_ = 3;
  rate_limiter_->consumeDescriptors(alice);

  // Peeking unseen wildcard values and non-matching descriptors must NOT allocate entries or evict
  // alice from the size-1 cache.
  std::vector<RateLimit::Descriptor> unseen{
      {{{"user", "bob"}}}, {{{"user", "charlie"}}}, {{{"other", "unmatched"}}}};
  std::vector<RateLimit::DescriptorStatus> unseen_statuses;
  auto unseen_res = rate_limiter_->peekDescriptors(unseen, &unseen_statuses);
  EXPECT_TRUE(unseen_res.allowed);
  ASSERT_EQ(unseen_statuses.size(), 3);
  EXPECT_EQ(unseen_statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(unseen_statuses[0].limit_remaining, 2);
  EXPECT_EQ(unseen_statuses[1].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(unseen_statuses[1].limit_remaining, 2);
  EXPECT_EQ(unseen_statuses[2].code, RateLimit::DescriptorStatus::Code::Unknown);

  // Alice's bucket and debt remain intact in the cache!
  std::vector<RateLimit::Descriptor> alice_peek{{{{"user", "alice"}}}};
  std::vector<RateLimit::DescriptorStatus> alice_statuses;
  auto alice_res = rate_limiter_->peekDescriptors(alice_peek, &alice_statuses);
  EXPECT_FALSE(alice_res.allowed);
  ASSERT_EQ(alice_statuses.size(), 1);
  EXPECT_EQ(alice_statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(alice_statuses[0].limit_remaining, 0);
  EXPECT_EQ(alice_statuses[0].duration_until_reset, std::chrono::milliseconds(200000));
}

TEST_F(PeekAndStatusTest, PeekDescriptorsScalesLimitRemainingByShareFactor) {
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 5, 5, "10s"),
                            *descriptors_.Add());
  auto share_provider = std::make_shared<testing::StrictMock<MockShareProvider>>();
  EXPECT_CALL(*share_provider, getTokensShareFactor()).WillRepeatedly(Return(0.5));
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(10000), 10, 10, dispatcher_, descriptors_, false, share_provider);

  // 5 raw tokens at share_factor 0.5 -> floor(5 * 0.5) = 2 request units remaining.
  std::vector<RateLimit::DescriptorStatus> statuses;
  auto res = rate_limiter_->peekDescriptors(descriptor_, &statuses);
  EXPECT_TRUE(res.allowed);
  ASSERT_EQ(statuses.size(), 1);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(statuses[0].limit_remaining, 2);
}

TEST_F(PeekAndStatusTest, PeekDescriptorsZeroCostProbeRequiresOneRequestCapacity) {
  // 1) Unshared bucket: max_tokens=2, tokens_per_fill=1, fill_interval=10s (0.1 tokens/s).
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 2, 1, "10s"),
                            *descriptors_.Add());
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(0), 0, 0, dispatcher_, descriptors_,
      /*always_consume_default_token_bucket=*/false);

  std::vector<RateLimit::Descriptor> zero_probe = descriptor_;
  zero_probe[0].hits_addend_ = 0;

  // Full bucket admits zero-cost probe.
  std::vector<RateLimit::DescriptorStatus> statuses;
  auto res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_TRUE(res.allowed);
  ASSERT_EQ(statuses.size(), 1);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(statuses[0].limit_remaining, 2);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(0));

  // Exhaust bucket to 0 tokens -> zero-cost probe must reject with 10s wait for 1 token.
  std::vector<RateLimit::Descriptor> drain = descriptor_;
  drain[0].hits_addend_ = 2;
  rate_limiter_->consumeDescriptors(drain);

  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_FALSE(res.allowed);
  ASSERT_EQ(statuses.size(), 1);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(statuses[0].limit_remaining, 0);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(10000));

  // Partially refilled (5s -> 0.5 tokens < 1.0) -> still OverLimit with 5s wait.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(5));
  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(statuses[0].limit_remaining, 0);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(5000));

  // Refilled to 1.0 token -> zero-cost probe now passes.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(5));
  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(statuses[0].limit_remaining, 1);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(0));

  // 2) Shared bucket (share_factor=0.5): 1 request requires 2 raw tokens (0.2 raw tokens/s).
  descriptors_.Clear();
  TestUtility::loadFromYaml(fmt::format(single_descriptor_config_yaml, 4, 2, "10s"),
                            *descriptors_.Add());
  auto share_provider = std::make_shared<testing::StrictMock<MockShareProvider>>();
  EXPECT_CALL(*share_provider, getTokensShareFactor()).WillRepeatedly(Return(0.5));
  rate_limiter_ = std::make_shared<LocalRateLimiterImpl>(
      std::chrono::milliseconds(0), 0, 0, dispatcher_, descriptors_, false, share_provider);

  // Drain all 4 raw tokens (hits_addend=2 / share_factor=0.5).
  rate_limiter_->consumeDescriptors(drain);

  // Empty shared bucket -> OverLimit with 10s wait for 2 raw tokens.
  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(statuses[0].limit_remaining, 0);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(10000));

  // Halfway refilled (5s -> 1.0 raw token < 2.0 shared threshold) -> still OverLimit with 5s wait.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(5));
  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_FALSE(res.allowed);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(statuses[0].limit_remaining, 0);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(5000));

  // Refilled to 2.0 raw tokens (1 shared request unit) -> passes.
  dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(5));
  res = rate_limiter_->peekDescriptors(zero_probe, &statuses);
  EXPECT_TRUE(res.allowed);
  EXPECT_EQ(statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(statuses[0].limit_remaining, 1);
  EXPECT_EQ(statuses[0].duration_until_reset, std::chrono::milliseconds(0));
}

TEST_F(LocalRateLimiterDescriptorImplTest, PeekClampsOverflowingDurationUntilReset) {
  // Huge deficit divided by tiny fill rate (1e9 / 1e-11 * 1000 = 1e23 ms) exceeds
  // std::chrono::milliseconds::max() and must clamp without overflow or UB.
  RateLimitTokenBucket bucket(1000000000ULL, 1, std::chrono::seconds(100000000000LL),
                              dispatcher_.timeSource(), /*shadow_mode=*/false);
  EXPECT_TRUE(bucket.consume(1.0, 1000000000ULL, /*overdraft=*/false));
  RateLimit::DescriptorStatus status;
  EXPECT_FALSE(bucket.peek(1.0, 1000000000ULL, /*is_refund=*/false, &status));
  EXPECT_EQ(status.code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ(status.duration_until_reset, std::chrono::milliseconds::max());
}

} // Namespace LocalRateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
