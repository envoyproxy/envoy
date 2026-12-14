#include <memory>
#include <string>
#include <vector>

#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/route/v3/route_components.pb.validate.h"

#include "source/common/http/header_map_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/common/ratelimit_config/ratelimit_config.h"

#include "test/extensions/filters/common/ratelimit_config/ratelimit_config_test.pb.h"
#include "test/extensions/filters/common/ratelimit_config/ratelimit_config_test.pb.validate.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/ratelimit/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/printers.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using testing::NiceMock;
using ::testing::Not;

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RateLimit {
namespace {

ProtoRateLimit parseRateLimitFromV3Yaml(const std::string& yaml_string) {
  ProtoRateLimit rate_limit;
  TestUtility::loadFromYaml(yaml_string, rate_limit);
  TestUtility::validate(rate_limit);
  return rate_limit;
}

TEST(BadRateLimitConfiguration, MissingActions) {
  EXPECT_THROW_WITH_REGEX(parseRateLimitFromV3Yaml("{}"), EnvoyException,
                          "value must contain at least");
}

TEST(BadRateLimitConfiguration, ActionsMissingRequiredFields) {
  const std::string yaml_one = R"EOF(
actions:
- request_headers: {}
  )EOF";

  EXPECT_THROW_WITH_REGEX(parseRateLimitFromV3Yaml(yaml_one), EnvoyException,
                          "value length must be at least");

  const std::string yaml_two = R"EOF(
actions:
- request_headers:
    header_name: test
  )EOF";

  EXPECT_THROW_WITH_REGEX(parseRateLimitFromV3Yaml(yaml_two), EnvoyException,
                          "value length must be at least");

  const std::string yaml_three = R"EOF(
actions:
- request_headers:
    descriptor_key: test
  )EOF";

  EXPECT_THROW_WITH_REGEX(parseRateLimitFromV3Yaml(yaml_three), EnvoyException,
                          "value length must be at least");
}

class RateLimitConfigTest : public testing::Test {
public:
  void setupTest(const std::string& yaml, bool no_limit = true) {
    test::extensions::filters::common::ratelimit_config::TestRateLimitConfig proto_config;
    TestUtility::loadFromYaml(yaml, proto_config);
    config_ = std::make_unique<Envoy::Extensions::Filters::Common::RateLimit::RateLimitConfig>(
        proto_config.rate_limits(), factory_context_, creation_status_, no_limit);
    stream_info_.downstream_connection_info_provider_->setRemoteAddress(default_remote_address_);
    stream_info_.route_ = route_;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  ProtobufMessage::NullValidationVisitorImpl any_validation_visitor_;
  absl::Status creation_status_;
  std::unique_ptr<Envoy::Extensions::Filters::Common::RateLimit::RateLimitConfig> config_;
  Http::TestRequestHeaderMapImpl headers_;
  Http::TestResponseHeaderMapImpl response_headers_;
  std::shared_ptr<Router::MockRoute> route_{new NiceMock<Router::MockRoute>()};
  Network::Address::InstanceConstSharedPtr default_remote_address_{
      new Network::Address::Ipv4Instance("10.0.0.1")};
  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(RateLimitConfigTest, DisableKeyIsNotAllowed) {
  {
    const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    stage: 2
    disable_key: anything
    limit:
      dynamic_metadata:
        metadata_key:
          key: key
          path:
          - key: key
  )EOF";

    factory_context_.cluster_manager_.initializeClusters({"www2"}, {});
    setupTest(yaml);
    EXPECT_THAT(creation_status_,
                HasStatusMessage("'stage' field and 'disable_key' field are not supported"));
  }
}

TEST_F(RateLimitConfigTest, LimitIsNotAllowed) {
  {
    const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    limit:
      dynamic_metadata:
        metadata_key:
          key: key
          path:
          - key: key
  )EOF";

    factory_context_.cluster_manager_.initializeClusters({"www2"}, {});
    setupTest(yaml);
    EXPECT_THAT(creation_status_, HasStatusMessage("'limit' field is not supported"));
  }
}

TEST_F(RateLimitConfigTest, NoAction) {
  {
    const std::string yaml = R"EOF(
actions:
- {}
  )EOF";

    ProtoRateLimit rate_limit;
    TestUtility::loadFromYaml(yaml, rate_limit);

    absl::Status creation_status;
    RateLimitPolicy policy(rate_limit, factory_context_, creation_status);

    EXPECT_TRUE(absl::StartsWith(creation_status.message(), "Unsupported rate limit action:"));
  }

  {
    const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - {}
  )EOF";

    factory_context_.cluster_manager_.initializeClusters({"www2"}, {});
    setupTest(yaml);

    EXPECT_TRUE(absl::StartsWith(creation_status_.message(), "Unsupported rate limit action:"));
  }
}

TEST_F(RateLimitConfigTest, EmptyRateLimit) {
  const std::string yaml = R"EOF(
rate_limits: []
  )EOF";

  factory_context_.cluster_manager_.initializeClusters({"www2"}, {});
  setupTest(yaml);

  EXPECT_TRUE(config_->empty());
}

TEST_F(RateLimitConfigTest, SinglePolicy) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
  )EOF";

  factory_context_.cluster_manager_.initializeClusters({"www2"}, {});
  setupTest(yaml);

  EXPECT_EQ(1U, config_->size());

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"remote_address", "10.0.0.1"}}}}),
              testing::ContainerEq(descriptors));
}

TEST_F(RateLimitConfigTest, MultiplePoliciesAndMultipleActions) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
    x_ratelimit_option: DRAFT_VERSION_03
  - actions:
    - destination_cluster: {}
    x_ratelimit_option: "OFF"
  )EOF";

  setupTest(yaml);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;

  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {Envoy::RateLimit::Descriptor{
                       {{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}},
                   Envoy::RateLimit::Descriptor{{{"destination_cluster", "fake_cluster"}}}}),
              testing::ContainerEq(descriptors));

  EXPECT_EQ(envoy::config::route::v3::RateLimit::DRAFT_VERSION_03,
            descriptors[0].x_ratelimit_option_);
  EXPECT_EQ(envoy::config::route::v3::RateLimit::OFF, descriptors[1].x_ratelimit_option_);
}

TEST_F(RateLimitConfigTest, MultiplePoliciesAndMultipleActionsAndOneForStreamDone) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
  - actions:
    - destination_cluster: {}
    apply_on_stream_done: true
  )EOF";

  setupTest(yaml);

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors, false);

    EXPECT_EQ(1, descriptors.size());

    EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({Envoy::RateLimit::Descriptor{
                    {{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}}}),
                testing::ContainerEq(descriptors));
  }

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors, true);

    EXPECT_EQ(1, descriptors.size());

    EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                    {Envoy::RateLimit::Descriptor{{{"destination_cluster", "fake_cluster"}}}}),
                testing::ContainerEq(descriptors));
  }
}

TEST_F(RateLimitConfigTest, MultiplePoliciesAndMultipleActionsAndBothForStreamDone) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
    apply_on_stream_done: true
  - actions:
    - destination_cluster: {}
    apply_on_stream_done: true
  )EOF";

  setupTest(yaml);

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors, false);

    EXPECT_EQ(0, descriptors.size());
  }

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors, true);

    EXPECT_EQ(2, descriptors.size());

    EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                    {Envoy::RateLimit::Descriptor{
                         {{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}},
                     Envoy::RateLimit::Descriptor{{{"destination_cluster", "fake_cluster"}}}}),
                testing::ContainerEq(descriptors));
  }
}

TEST_F(RateLimitConfigTest, HasHitsAddendButEmtpy) {
  const std::string yaml = R"EOF(
    actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend: {}
  )EOF";

  ProtoRateLimit rate_limit;
  TestUtility::loadFromYaml(yaml, rate_limit);

  absl::Status creation_status;
  RateLimitPolicy policy(rate_limit, factory_context_, creation_status);

  EXPECT_TRUE(absl::StartsWith(creation_status.message(),
                               "hits_addend must contain either a format or a number"));
}

TEST_F(RateLimitConfigTest, HasHitsAddendButBothAreSet) {
  const std::string yaml = R"EOF(
    actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend:
      number: 1
      format: "%BYTES_RECEIVED%"
  )EOF";

  ProtoRateLimit rate_limit;
  TestUtility::loadFromYaml(yaml, rate_limit);

  absl::Status creation_status;
  RateLimitPolicy policy(rate_limit, factory_context_, creation_status);

  EXPECT_TRUE(absl::StartsWith(creation_status.message(),
                               "hits_addend must contain either a format or a number"));
}

TEST_F(RateLimitConfigTest, HasHitsAddendButFormatWrong) {
  const std::string yaml = R"EOF(
    actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend:
      format: "%BYTES_RECEIVED%%BYTES_RECEIVED%"
  )EOF";

  ProtoRateLimit rate_limit;
  TestUtility::loadFromYaml(yaml, rate_limit);

  absl::Status creation_status;
  RateLimitPolicy policy(rate_limit, factory_context_, creation_status);

  std::cout << creation_status.message() << std::endl;
  EXPECT_EQ(creation_status.message(), "hits_addend format must contain exactly one substitution");
}

TEST_F(RateLimitConfigTest, MultiplePoliciesAndMultipleActionsAndHitsAddend) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend:
      format: "%BYTES_RECEIVED%"
  - actions:
    - destination_cluster: {}
    hits_addend:
      number: 3
  )EOF";

  setupTest(yaml);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;

  stream_info_.bytes_received_ = 321;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  std::vector<Envoy::RateLimit::Descriptor> expected_descriptors = {
      {{{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}},
      {{{"destination_cluster", "fake_cluster"}}}};

  EXPECT_THAT(expected_descriptors, testing::ContainerEq(descriptors));
  EXPECT_EQ(321, descriptors[0].hits_addend_.value());
  EXPECT_EQ(3, descriptors[1].hits_addend_.value());
}

TEST_F(RateLimitConfigTest, MultipleActionsAndStringHitsAddend) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend:
      format: "%REQ(x-test-hits-addend)%"
  )EOF";

  setupTest(yaml);

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    headers_.setCopy(Http::LowerCaseString("x-test-hits-addend"), "321");
    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);
    std::vector<Envoy::RateLimit::Descriptor> expected_descriptors = {
        {{{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}}};

    EXPECT_THAT(expected_descriptors, testing::ContainerEq(descriptors));
    EXPECT_EQ(321, descriptors[0].hits_addend_.value());
  }

  {
    // A formatted cost below one truncates to zero.
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    headers_.setCopy(Http::LowerCaseString("x-test-hits-addend"), "0.5");
    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);
    ASSERT_EQ(1, descriptors.size());
    EXPECT_EQ(0, descriptors[0].hits_addend_.value());
  }

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    headers_.setCopy(Http::LowerCaseString("x-test-hits-addend"), "-1");
    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

    EXPECT_TRUE(descriptors.empty());
  }

  {
    std::vector<Envoy::RateLimit::Descriptor> descriptors;

    headers_.setCopy(Http::LowerCaseString("x-test-hits-addend"), "11000000000");
    config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

    EXPECT_TRUE(descriptors.empty());
  }
}

TEST_F(RateLimitConfigTest, MultiplePoliciesAndMultipleActionsAndIsNegative) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - remote_address: {}
    - destination_cluster: {}
    hits_addend:
      format: "%BYTES_RECEIVED%"
      is_negative_hits: true
  - actions:
    - destination_cluster: {}
    hits_addend:
      number: 3
      is_negative_hits: true
  )EOF";

  setupTest(yaml);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;

  stream_info_.bytes_received_ = 321;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  std::vector<Envoy::RateLimit::Descriptor> expected_descriptors = {
      {{{"remote_address", "10.0.0.1"}, {"destination_cluster", "fake_cluster"}}},
      {{{"destination_cluster", "fake_cluster"}}}};

  EXPECT_THAT(expected_descriptors, testing::ContainerEq(descriptors));
  EXPECT_EQ(321, descriptors[0].hits_addend_.value());
  EXPECT_TRUE(descriptors[0].is_negative_hits_);
  EXPECT_EQ(3, descriptors[1].hits_addend_.value());
  EXPECT_TRUE(descriptors[1].is_negative_hits_);
}

// When the limit override is allowed (no_limit = false), it is parsed from dynamic metadata
// and applied to the generated descriptor.
TEST_F(RateLimitConfigTest, LimitOverrideApplied) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: limited_fake_key
    limit:
      dynamic_metadata:
        metadata_key:
          key: test.filter.key
          path:
          - key: test
  )EOF";

  setupTest(yaml, /*no_limit=*/false);
  ASSERT_OK(creation_status_);

  const std::string metadata_yaml = R"EOF(
filter_metadata:
  test.filter.key:
    test:
      requests_per_unit: 42
      unit: HOUR
  )EOF";
  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  std::vector<Envoy::RateLimit::Descriptor> expected_descriptors = {
      {{{"generic_key", "limited_fake_key"}}}};
  expected_descriptors[0].limit_ = {42, envoy::type::v3::RateLimitUnit::HOUR};
  EXPECT_THAT(expected_descriptors, testing::ContainerEq(descriptors));
}

TEST_F(RateLimitConfigTest, StaticLimitOverrideApplied) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: limited_fake_key
    limit:
      rate_limit:
        requests_per_unit: 42
        unit: HOUR
  )EOF";

  setupTest(yaml, /*no_limit=*/false);
  ASSERT_OK(creation_status_);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  std::vector<Envoy::RateLimit::Descriptor> expected_descriptors = {
      {{{"generic_key", "limited_fake_key"}}}};
  expected_descriptors[0].limit_ = {42, envoy::type::v3::RateLimitUnit::HOUR};
  EXPECT_THAT(expected_descriptors, testing::ContainerEq(descriptors));
}

// The key regression: the per-descriptor limit override and the per-request hits_addend can
// be used together on the same rule. See https://github.com/envoyproxy/envoy/issues/45611.
TEST_F(RateLimitConfigTest, LimitOverrideWithHitsAddend) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: limited_fake_key
    hits_addend:
      format: "%DYNAMIC_METADATA(test.filter.key:tokens)%"
    limit:
      dynamic_metadata:
        metadata_key:
          key: test.filter.key
          path:
          - key: test
  )EOF";

  setupTest(yaml, /*no_limit=*/false);
  ASSERT_OK(creation_status_);

  const std::string metadata_yaml = R"EOF(
filter_metadata:
  test.filter.key:
    tokens: 7
    test:
      requests_per_unit: 42
      unit: HOUR
  )EOF";
  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  ASSERT_EQ(1, descriptors.size());
  // Both the cost (hits_addend) and the per-descriptor limit override are present.
  EXPECT_EQ(7, descriptors[0].hits_addend_.value());
  ASSERT_TRUE(descriptors[0].limit_.has_value());
  EXPECT_EQ(42, descriptors[0].limit_->requests_per_unit_);
  EXPECT_EQ(envoy::type::v3::RateLimitUnit::HOUR, descriptors[0].limit_->unit_);
}

// When response headers are wired into the formatter context (as they are on the
// apply_on_stream_done path), %RESP(<header>)% in hits_addend.format resolves to the
// response header value on the per-descriptor field.
TEST_F(RateLimitConfigTest, HitsAddendFromResponseHeader) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: fake_key
    hits_addend:
      format: "%RESP(x-actual-cost)%"
    apply_on_stream_done: true
  )EOF";

  setupTest(yaml);
  ASSERT_OK(creation_status_);

  response_headers_.addCopy("x-actual-cost", "7");

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, &response_headers_, stream_info_, "", descriptors,
                               /*on_stream_done=*/true);

  ASSERT_EQ(1, descriptors.size());
  ASSERT_TRUE(descriptors[0].hits_addend_.has_value());
  EXPECT_EQ(7, descriptors[0].hits_addend_.value());
}

// Backward compatibility: with no response headers in the context (e.g. the request-time
// path, where response_headers is nullptr), %RESP(<header>)% resolves to a non-numeric value
// and the whole descriptor is dropped -- exactly the pre-change behavior.
TEST_F(RateLimitConfigTest, HitsAddendResponseHeaderMissingDropsDescriptor) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: fake_key
    hits_addend:
      format: "%RESP(x-actual-cost)%"
    apply_on_stream_done: true
  )EOF";

  setupTest(yaml);
  ASSERT_OK(creation_status_);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, /*response_headers=*/nullptr, stream_info_, "",
                               descriptors, /*on_stream_done=*/true);

  EXPECT_EQ(0, descriptors.size());
}

// When the override metadata is missing, the descriptor is still produced without a limit.
TEST_F(RateLimitConfigTest, LimitOverrideNotFound) {
  const std::string yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: limited_fake_key
    limit:
      dynamic_metadata:
        metadata_key:
          key: unknown.key
          path:
          - key: test
  )EOF";

  setupTest(yaml, /*no_limit=*/false);
  ASSERT_OK(creation_status_);

  const std::string metadata_yaml = R"EOF(
filter_metadata:
  test.filter.key:
    test:
      requests_per_unit: 42
      unit: HOUR
  )EOF";
  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());

  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  config_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  ASSERT_EQ(1, descriptors.size());
  EXPECT_FALSE(descriptors[0].limit_.has_value());
}

class RateLimitPolicyTest : public testing::Test {
public:
  void setupTest(const std::string& yaml) {
    rate_limit_entry_ = std::make_unique<RateLimitPolicy>(parseRateLimitFromV3Yaml(yaml),
                                                          factory_context_, creation_status_);
    descriptors_.clear();
    stream_info_.downstream_connection_info_provider_->setRemoteAddress(default_remote_address_);
    stream_info_.route_ = route_;
  }

  TestScopedRuntime scoped_runtime_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  std::unique_ptr<RateLimitPolicy> rate_limit_entry_;
  absl::Status creation_status_;
  Http::TestRequestHeaderMapImpl headers_;
  std::shared_ptr<Router::MockRoute> route_{new NiceMock<Router::MockRoute>()};

  std::vector<Envoy::RateLimit::Descriptor> descriptors_;
  Network::Address::InstanceConstSharedPtr default_remote_address_{
      new Network::Address::Ipv4Instance("10.0.0.1")};
  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info_;
};

class RateLimitPolicyIpv6Test : public testing::Test {
public:
  void setupTest(const std::string& yaml) {
    absl::Status creation_status;
    rate_limit_entry_ = std::make_unique<RateLimitPolicy>(parseRateLimitFromV3Yaml(yaml),
                                                          factory_context_, creation_status);
    THROW_IF_NOT_OK(creation_status); // NOLINT
    descriptors_.clear();
    stream_info_.downstream_connection_info_provider_->setRemoteAddress(default_remote_address_);
    stream_info_.route_ = route_;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  std::unique_ptr<RateLimitPolicy> rate_limit_entry_;
  Http::TestRequestHeaderMapImpl headers_;
  std::vector<Envoy::RateLimit::Descriptor> descriptors_;
  std::shared_ptr<Router::MockRoute> route_{new NiceMock<Router::MockRoute>()};

  Network::Address::InstanceConstSharedPtr default_remote_address_{
      new Network::Address::Ipv6Instance("2001:abcd:ef01:2345:6789:abcd:ef01:234")};
  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(RateLimitPolicyTest, RemoteAddress) {
  const std::string yaml = R"EOF(
actions:
- remote_address: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"remote_address", "10.0.0.1"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MaskedRemoteAddressIpv4Default) {
  const std::string yaml = R"EOF(
actions:
- masked_remote_address: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"masked_remote_address", "10.0.0.1/32"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MaskedRemoteAddressIpv4) {
  const std::string yaml = R"EOF(
actions:
- masked_remote_address:
    v4_prefix_mask_len: 16
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"masked_remote_address", "10.0.0.0/16"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyIpv6Test, MaskedRemoteAddressIpv6Default) {
  const std::string yaml = R"EOF(
actions:
- masked_remote_address: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"masked_remote_address", "2001:abcd:ef01:2345:6789:abcd:ef01:234/128"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyIpv6Test, MaskedRemoteAddressIpv6) {
  const std::string yaml = R"EOF(
actions:
- masked_remote_address:
    v6_prefix_mask_len: 64
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"masked_remote_address", "2001:abcd:ef01:2345::/64"}}}}),
              testing::ContainerEq(descriptors_));
}

// Verify no descriptor is emitted if remote is a pipe.
TEST_F(RateLimitPolicyTest, PipeAddress) {
  const std::string yaml = R"EOF(
actions:
- remote_address: {}
  )EOF";

  setupTest(yaml);

  stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      *Network::Address::PipeInstance::create("/hello"));
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, SourceService) {
  const std::string yaml = R"EOF(
actions:
- source_cluster: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"source_cluster", "service_cluster"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, DestinationService) {
  const std::string yaml = R"EOF(
actions:
- destination_cluster: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"destination_cluster", "fake_cluster"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, RequestHeaders) {
  const std::string yaml = R"EOF(
actions:
- request_headers:
    header_name: x-header-name
    descriptor_key: my_header_name
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_header_name", "test_value"}}}}),
              testing::ContainerEq(descriptors_));
}

// Validate that a descriptor is added if the missing request header
// has skip_if_absent set to true
TEST_F(RateLimitPolicyTest, RequestHeadersWithSkipIfAbsent) {
  const std::string yaml = R"EOF(
actions:
- request_headers:
    header_name: x-header-name
    descriptor_key: my_header_name
    skip_if_absent: false
- request_headers:
    header_name: x-header
    descriptor_key: my_header
    skip_if_absent: true
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_header_name", "test_value"}}}}),
              testing::ContainerEq(descriptors_));
}

// Tests if the descriptors are added if one of the headers is missing
// and skip_if_absent is set to default value which is false
TEST_F(RateLimitPolicyTest, RequestHeadersWithDefaultSkipIfAbsent) {
  const std::string yaml = R"EOF(
actions:
- request_headers:
    header_name: x-header-name
    descriptor_key: my_header_name
    skip_if_absent: false
- request_headers:
    header_name: x-header
    descriptor_key: my_header
    skip_if_absent: false
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{"x-header-test", "test_value"}};

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, RequestHeadersNoMatch) {
  const std::string yaml = R"EOF(
actions:
- request_headers:
    header_name: x-header
    descriptor_key: my_header_name
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, RateLimitKey) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: fake_key
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"generic_key", "fake_key"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyWithSetDescriptorKey) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: fake_key
    descriptor_value: fake_value
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyWithEmptyDescriptorKey) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: ""
    descriptor_value: fake_value
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"generic_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MetaDataMatchDynamicSourceByDefault) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    default_value: fake_value
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    test:
      prop: foo
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "foo"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MetaDataMatchDynamicSource) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    default_value: fake_value
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
    source: DYNAMIC
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    test:
      prop: foo
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "foo"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MetaDataMatchRouteEntrySource) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    default_value: fake_value
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
    source: ROUTE_ENTRY
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    test:
      prop: foo
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, route_->metadata_);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "foo"}}}}),
              testing::ContainerEq(descriptors_));
}

// Tests that the default_value is used in the descriptor when the metadata_key is empty.
TEST_F(RateLimitPolicyTest, MetaDataNoMatchWithDefaultValue) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    default_value: fake_value
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    another_key:
      prop: foo
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MetaDataNoMatch) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    another_key:
      prop: foo
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, MetaDataEmptyValue) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    test:
      prop: ""
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

// Tests that no descriptors are generated when both the metadata_key and default_value are empty.
TEST_F(RateLimitPolicyTest, MetaDataAndDefaultValueEmpty) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: fake_key
    descriptor_value: fake_value
- metadata:
    descriptor_key: fake_key
    default_value: ""
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    another_key:
      prop: ""
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

// Tests that no descriptor is generated when both the metadata_key and default_value are empty,
// and skip_if_absent is set to true.
TEST_F(RateLimitPolicyTest, MetaDataAndDefaultValueEmptySkipIfAbsent) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: fake_key
    descriptor_value: fake_value
- metadata:
    descriptor_key: fake_key
    default_value: ""
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
    skip_if_absent: true
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    another_key:
      prop: ""
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, MetaDataNonStringNoMatch) {
  const std::string yaml = R"EOF(
actions:
- metadata:
    descriptor_key: fake_key
    metadata_key:
      key: 'envoy.xxx'
      path:
      - key: test
      - key: prop
  )EOF";

  setupTest(yaml);

  std::string metadata_yaml = R"EOF(
filter_metadata:
  envoy.xxx:
    test:
      prop:
        foo: bar
  )EOF";

  TestUtility::loadFromYaml(metadata_yaml, stream_info_.dynamicMetadata());
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, HeaderValueMatch) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: fake_value
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchDescriptorKey) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_key: fake_key
    descriptor_value: fake_value
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchNoMatch) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: fake_value
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "not_same_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchHeadersNotPresent) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: fake_value
    expect_match: false
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "not_same_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchHeadersPresent) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: fake_value
    expect_match: false
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatch) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: fake_value
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchDescriptorKey) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_key: fake_key
    descriptor_value: fake_value
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"fake_key", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchNoMatch) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: fake_value
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=not_same_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchExpectNoMatch) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: fake_value
    expect_match: false
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=not_same_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "fake_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchExpectNoMatchFailed) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: fake_value
    expect_match: false
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, CompoundActions) {
  const std::string yaml = R"EOF(
actions:
- destination_cluster: {}
- source_cluster: {}
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>(
          {{{{"destination_cluster", "fake_cluster"}, {"source_cluster", "service_cluster"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, CompoundActionsNoDescriptor) {
  const std::string yaml = R"EOF(
actions:
- destination_cluster: {}
- header_value_match:
    descriptor_value: fake_value
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

const std::string RequestHeaderMatchInputDescriptor = R"EOF(
actions:
- extension:
    name: my_header_name
    typed_config:
      "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
      header_name: x-header-name
  )EOF";

TEST_F(RateLimitPolicyTest, RequestMatchInput) {
  setupTest(RequestHeaderMatchInputDescriptor);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_header_name", "test_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, RequestMatchInputEmpty) {
  setupTest(RequestHeaderMatchInputDescriptor);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_FALSE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, RequestMatchInputSkip) {
  setupTest(RequestHeaderMatchInputDescriptor);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                         descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

class ExtensionDescriptorFactory : public Envoy::RateLimit::DescriptorProducerFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  std::string name() const override { return "test.descriptor_producer"; }

  absl::StatusOr<Envoy::RateLimit::DescriptorProducerPtr>
  createDescriptorProducerFromProto(const Protobuf::Message&,
                                    Server::Configuration::CommonFactoryContext&) override {
    if (!return_valid_producer_) {
      return absl::InvalidArgumentError("Rate limit descriptor extension failed: invalid producer");
    }
    return std::make_unique<Router::SourceClusterAction>();
  }
  bool return_valid_producer_{true};
};

TEST_F(RateLimitPolicyTest, ExtensionDescriptorProducer) {
  const std::string ExtensionDescriptor = R"EOF(
actions:
- extension:
    name: test.descriptor_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key: value
  )EOF";

  {
    ExtensionDescriptorFactory factory;
    Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);

    setupTest(ExtensionDescriptor);

    rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "service_cluster",
                                           descriptors_);
    EXPECT_THAT(
        std::vector<Envoy::RateLimit::Descriptor>({{{{"source_cluster", "service_cluster"}}}}),
        testing::ContainerEq(descriptors_));
  }

  {
    ExtensionDescriptorFactory factory;
    factory.return_valid_producer_ = false;
    Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);

    setupTest(ExtensionDescriptor);

    EXPECT_TRUE(
        absl::StartsWith(creation_status_.message(), "Rate limit descriptor extension failed:"));
  }
}

TEST_F(RateLimitPolicyTest, QueryParametersBasicMatch) {
  const std::string yaml = R"EOF(
actions:
- query_parameters:
    query_parameter_name: x-parameter-name
    descriptor_key: my_param
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_param", "test_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParametersSkipIfAbsentFalse) {
  const std::string yaml = R"EOF(
actions:
- query_parameters:
    query_parameter_name: x-parameter-name
    descriptor_key: my_param
    skip_if_absent: false
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/no-match"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, QueryParametersSkipIfAbsentTrue) {
  const std::string yaml = R"EOF(
actions:
- query_parameters:
    query_parameter_name: x-parameter-name
    descriptor_key: my_param
    skip_if_absent: true
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/no-match"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_FALSE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, QueryParametersMultipleValues) {
  const std::string yaml = R"EOF(
actions:
- query_parameters:
    query_parameter_name: x-parameter-name
    descriptor_key: my_param
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{
      {":path", "/?x-parameter-name=value1&x-parameter-name=value2"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_param", "value1"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParametersUrlEncoding) {
  const std::string yaml = R"EOF(
actions:
- query_parameters:
    query_parameter_name: test-parameter
    descriptor_key: my_param
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?test-parameter=hello%20world"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_param", "hello world"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyValidationInvalidFormat) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%INVALID_COMMAND%"
  )EOF";

  absl::Status creation_status;
  RateLimitPolicy policy(parseRateLimitFromV3Yaml(yaml), factory_context_, creation_status);

  EXPECT_THAT(creation_status, Not(IsOk()));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchValidationInvalidFormat) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%INVALID_COMMAND%"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  absl::Status creation_status;
  RateLimitPolicy policy(parseRateLimitFromV3Yaml(yaml), factory_context_, creation_status);

  EXPECT_THAT(creation_status, Not(IsOk()));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchValidationInvalidFormat) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%INVALID_COMMAND%"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  absl::Status creation_status;
  RateLimitPolicy policy(parseRateLimitFromV3Yaml(yaml), factory_context_, creation_status);

  EXPECT_THAT(creation_status, Not(IsOk()));
}

TEST_F(RateLimitPolicyTest, GenericKeyWithMultipleFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(header1)%%REQ(header2)%"
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("header1"), "value1");
  headers_.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters should concatenate their results
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"generic_key", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchWithMultipleFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(header1)%%REQ(header2)%"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");
  headers_.setCopy(Http::LowerCaseString("header1"), "value1");
  headers_.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters should concatenate their results
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchWithMultipleFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(header1)%%REQ(header2)%"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};
  header.setCopy(Http::LowerCaseString("header1"), "value1");
  header.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters should concatenate their results
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyWithDefaultValuePlainString) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: "user_key"
    descriptor_value: "static_value"
    default_value: "should_not_be_used"
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // When descriptor_value is a plain string, it should always be used
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"user_key", "static_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HitsAddendWithInvalidStringValue) {
  const std::string yaml = R"EOF(
actions:
- remote_address: {}
- destination_cluster: {}
hits_addend:
  format: "%REQ(x-invalid-hits)%"
  )EOF";

  ProtoRateLimit rate_limit;
  TestUtility::loadFromYaml(yaml, rate_limit);

  absl::Status creation_status;
  RateLimitPolicy policy(rate_limit, factory_context_, creation_status);
  EXPECT_OK(creation_status);

  std::vector<Envoy::RateLimit::Descriptor> descriptors;

  // Test with invalid string value (non-numeric)
  headers_.setCopy(Http::LowerCaseString("x-invalid-hits"), "not_a_number");
  policy.populateDescriptors(headers_, nullptr, stream_info_, "", descriptors);

  // Should not add descriptor when hits_addend is invalid
  EXPECT_TRUE(descriptors.empty());
}

TEST_F(RateLimitPolicyTest, GenericKeyWithSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: "user_key"
    descriptor_value: "%REQ(x-custom-header)%"
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-custom-header"), "my_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"user_key", "my_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchWithSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(x-user-id)%"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");
  headers_.setCopy(Http::LowerCaseString("x-user-id"), "user123");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "user123"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchWithSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(x-session-id)%"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};
  header.setCopy(Http::LowerCaseString("x-session-id"), "session456");

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "session456"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyWithPlainStringNoSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: my_key
    descriptor_value: "plain_static_value"
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Plain string value should work without substitution
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"my_key", "plain_static_value"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchWithPlainStringNoSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "static_match_value"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Plain string value should work without substitution
  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "static_match_value"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchWithPlainStringNoSubstitution) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "static_query_value"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // Plain string value should work without substitution
  EXPECT_THAT(
      std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "static_query_value"}}}}),
      testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyPartialEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(header1)%%REQ(missing-header)%%REQ(header2)%"
    default_value: "default_val"
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("header1"), "value1");
  headers_.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Even though one formatter returns empty, the final concatenated result is not empty
  // so the actual concatenated value should be used instead of default
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"generic_key", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyAllEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(missing1)%%REQ(missing2)%"
    default_value: "default_val"
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // All formatters return empty, so default_value should be used
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"generic_key", "default_val"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyAllEmptyNoDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(missing1)%%REQ(missing2)%"
  )EOF";

  setupTest(yaml);

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // All formatters return empty and no default_value, so descriptor should be skipped
  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, GenericKeyMixedStaticAndDynamicFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  headers_.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters with static text should concatenate properly
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"generic_key", "dynamic1_static_value_dynamic2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, GenericKeyFormatterDisabled) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  headers_.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // With formatter disabled (default), descriptor_value should be used as literal string
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"generic_key", "%REQ(header1)%_static_value_%REQ(header2)%"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchPartialEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(header1)%%REQ(missing-header)%%REQ(header2)%"
    default_value: "default_val"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");
  headers_.setCopy(Http::LowerCaseString("header1"), "value1");
  headers_.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Even though one formatter returns empty, the final concatenated result is not empty
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchAllEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(missing1)%%REQ(missing2)%"
    default_value: "default_val"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // All formatters return empty, so default_value should be used
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"header_match", "default_val"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchMixedStaticAndDynamicFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");
  headers_.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  headers_.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters with static text should concatenate properly
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"header_match", "dynamic1_static_value_dynamic2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, HeaderValueMatchFormatterDisabled) {
  const std::string yaml = R"EOF(
actions:
- header_value_match:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
    headers:
    - name: x-header-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  headers_.setCopy(Http::LowerCaseString("x-header-name"), "test_value");
  headers_.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  headers_.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // With formatter disabled (default), descriptor_value should be used as literal string
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"header_match", "%REQ(header1)%_static_value_%REQ(header2)%"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchPartialEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(header1)%%REQ(missing-header)%%REQ(header2)%"
    default_value: "default_val"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};
  header.setCopy(Http::LowerCaseString("header1"), "value1");
  header.setCopy(Http::LowerCaseString("header2"), "value2");

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // Even though one formatter returns empty, the final concatenated result is not empty
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "value1value2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchAllEmptyWithDefault) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(missing1)%%REQ(missing2)%"
    default_value: "default_val"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // All formatters return empty, so default_value should be used
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"query_match", "default_val"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchMixedStaticAndDynamicFormatters) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};
  header.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  header.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // Multiple formatters with static text should concatenate properly
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"query_match", "dynamic1_static_value_dynamic2"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, QueryParameterValueMatchFormatterDisabled) {
  const std::string yaml = R"EOF(
actions:
- query_parameter_value_match:
    descriptor_value: "%REQ(header1)%_static_value_%REQ(header2)%"
    query_parameters:
    - name: x-parameter-name
      string_match:
        exact: test_value
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header{{":path", "/?x-parameter-name=test_value"}};
  header.setCopy(Http::LowerCaseString("header1"), "dynamic1");
  header.setCopy(Http::LowerCaseString("header2"), "dynamic2");

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);

  // With formatter disabled (default), descriptor_value should be used as literal string
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>(
                  {{{{"query_match", "%REQ(header1)%_static_value_%REQ(header2)%"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, RemoteAddressMatch) {
  const std::string yaml = R"EOF(
actions:
- remote_address_match:
    descriptor_value: "%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT%"
    address_matcher:
      ranges:
      - address_prefix: "10.0.0.0"
        prefix_len: 8
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header;
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);
  EXPECT_THAT(std::vector<Envoy::RateLimit::Descriptor>({{{{"remote_address_match", "10.0.0.1"}}}}),
              testing::ContainerEq(descriptors_));
}

TEST_F(RateLimitPolicyTest, RemoteAddressMatchNoMatch) {
  const std::string yaml = R"EOF(
actions:
- remote_address_match:
    descriptor_value: "%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT%"
    address_matcher:
      ranges:
      - address_prefix: "10.0.0.0"
        prefix_len: 8
  )EOF";

  setupTest(yaml);
  Http::TestRequestHeaderMapImpl header;
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("192.168.1.1"));

  rate_limit_entry_->populateDescriptors(header, nullptr, stream_info_, "", descriptors_);
  EXPECT_TRUE(descriptors_.empty());
}

class MultiTupleDescriptorProducer : public Envoy::RateLimit::DescriptorProducer {
public:
  MultiTupleDescriptorProducer(std::vector<Envoy::RateLimit::DescriptorEntries> tuples,
                               bool succeed = true)
      : tuples_(std::move(tuples)), succeed_(succeed) {}

  bool populateDescriptor(Envoy::RateLimit::DescriptorEntry&, const std::string&,
                          const Http::RequestHeaderMap&,
                          const StreamInfo::StreamInfo&) const override {
    return false;
  }

  bool populateDescriptors(std::vector<Envoy::RateLimit::DescriptorEntries>& entry_tuples,
                           const std::string&, const Http::RequestHeaderMap&,
                           const StreamInfo::StreamInfo&) const override {
    if (!succeed_) {
      return false;
    }
    entry_tuples.insert(entry_tuples.end(), tuples_.begin(), tuples_.end());
    return true;
  }

private:
  std::vector<Envoy::RateLimit::DescriptorEntries> tuples_;
  bool succeed_;
};

class MultiTupleDescriptorFactory : public Envoy::RateLimit::DescriptorProducerFactory {
public:
  MultiTupleDescriptorFactory(std::string name,
                              std::vector<Envoy::RateLimit::DescriptorEntries> tuples,
                              bool succeed = true)
      : name_(std::move(name)), tuples_(std::move(tuples)), succeed_(succeed) {}

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  std::string name() const override { return name_; }

  absl::StatusOr<Envoy::RateLimit::DescriptorProducerPtr>
  createDescriptorProducerFromProto(const Protobuf::Message& message,
                                    Server::Configuration::CommonFactoryContext&) override {
    const auto& config = dynamic_cast<const Protobuf::Struct&>(message);
    auto it = config.fields().find("key");
    if (it != config.fields().end() && config.fields().contains("values")) {
      std::vector<Envoy::RateLimit::DescriptorEntries> parsed_tuples;
      const std::string& key = it->second.string_value();
      for (const auto& val : config.fields().at("values").list_value().values()) {
        parsed_tuples.push_back({{key, val.string_value()}});
      }
      return std::make_unique<MultiTupleDescriptorProducer>(std::move(parsed_tuples), succeed_);
    }
    return std::make_unique<MultiTupleDescriptorProducer>(tuples_, succeed_);
  }

private:
  std::string name_;
  std::vector<Envoy::RateLimit::DescriptorEntries> tuples_;
  bool succeed_;
};

TEST_F(RateLimitPolicyTest, MultiTupleFanOutWithSharedFields) {
  const std::string yaml = R"EOF(
hits_addend:
  number: 42
  is_negative_hits: true
limit:
  rate_limit:
    requests_per_unit: 100
    unit: MINUTE
x_ratelimit_option: "OFF"
actions:
- request_headers:
    header_name: x-tenant
    descriptor_key: tenant
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
- generic_key:
    descriptor_key: metric
    descriptor_value: tokens
  )EOF";

  MultiTupleDescriptorFactory factory(
      "test.multi_tuple_producer",
      {
          {{"provider", "anthropic"}, {"model", "claude-haiku"}, {"", "ignored"}},
          {{"provider", "openai"}, {"model", "gpt-4o"}},
      });
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);

  absl::Status status;
  RateLimitPolicy policy(parseRateLimitFromV3Yaml(yaml), factory_context_, status,
                         /*no_limit=*/false);
  ASSERT_TRUE(status.ok());

  headers_.setCopy(Http::LowerCaseString("x-tenant"), "acme");
  policy.populateDescriptors(headers_, nullptr, stream_info_, "service_cluster", descriptors_);

  ASSERT_EQ(2, descriptors_.size());
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"tenant", "acme"},
                                                 {"provider", "anthropic"},
                                                 {"model", "claude-haiku"},
                                                 {"metric", "tokens"}}),
            descriptors_[0].entries_);
  EXPECT_EQ(
      (Envoy::RateLimit::DescriptorEntries{
          {"tenant", "acme"}, {"provider", "openai"}, {"model", "gpt-4o"}, {"metric", "tokens"}}),
      descriptors_[1].entries_);
  for (const auto& descriptor : descriptors_) {
    ASSERT_TRUE(descriptor.hits_addend_.has_value());
    EXPECT_EQ(42, descriptor.hits_addend_.value());
    EXPECT_TRUE(descriptor.is_negative_hits_);
    ASSERT_TRUE(descriptor.limit_.has_value());
    EXPECT_EQ(100, descriptor.limit_->requests_per_unit_);
    EXPECT_EQ(envoy::type::v3::RateLimitUnit::MINUTE, descriptor.limit_->unit_);
    EXPECT_EQ(envoy::config::route::v3::RateLimit::OFF, descriptor.x_ratelimit_option_);
  }
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutCartesianProduct) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key: a
        values: ["1", "2"]
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key: b
        values: ["x", "y"]
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_producer", {});
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);

  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  ASSERT_EQ(4, descriptors_.size());
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"a", "1"}, {"b", "x"}}),
            descriptors_[0].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"a", "1"}, {"b", "y"}}),
            descriptors_[1].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"a", "2"}, {"b", "x"}}),
            descriptors_[2].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"a", "2"}, {"b", "y"}}),
            descriptors_[3].entries_);
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutReturnsTrueWithEmptyVectorAbortsPolicy) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: prefix
    descriptor_value: val
- extension:
    name: test.multi_tuple_empty
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_empty", {}, /*succeed=*/true);
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);
  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutReturnsFalseAbortsPolicy) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: prefix
    descriptor_value: val
- extension:
    name: test.multi_tuple_fail
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_fail", {{{"k", "v"}}}, /*succeed=*/false);
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);
  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutFollowedByFailingActionAbortsWithNoPartialOutput) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
- request_headers:
    header_name: x-required-header
    descriptor_key: req
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_producer",
                                      {{{"model", "m1"}}, {{"model", "m2"}}});
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);
  EXPECT_TRUE(descriptors_.empty());
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutFollowedBySkipIfAbsentMissingHeader) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
- request_headers:
    header_name: x-optional-header
    descriptor_key: opt
    skip_if_absent: true
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_producer",
                                      {{{"model", "m1"}}, {{"model", "m2"}}});
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  ASSERT_EQ(2, descriptors_.size());
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"model", "m1"}}), descriptors_[0].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"model", "m2"}}), descriptors_[1].entries_);
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutDeduplicatesIdenticalAndCollapsedTuples) {
  const std::string yaml = R"EOF(
actions:
- generic_key:
    descriptor_key: tenant
    descriptor_value: acme
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  MultiTupleDescriptorFactory factory("test.multi_tuple_producer", {
                                                                       {{"model", "m1"}},
                                                                       {{"", "collapsed-1"}},
                                                                       {{"model", "m2"}},
                                                                       {{"model", "m1"}},
                                                                       {{"", "collapsed-2"}},
                                                                       {{"model", "m3"}},
                                                                   });
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);
  rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);

  // Order-preserving deduplication (including shifting unique entries after duplicates):
  // m1, collapsed (tenant only), m2, m3.
  ASSERT_EQ(4, descriptors_.size());
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"tenant", "acme"}, {"model", "m1"}}),
            descriptors_[0].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"tenant", "acme"}}), descriptors_[1].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"tenant", "acme"}, {"model", "m2"}}),
            descriptors_[2].entries_);
  EXPECT_EQ((Envoy::RateLimit::DescriptorEntries{{"tenant", "acme"}, {"model", "m3"}}),
            descriptors_[3].entries_);
}

TEST_F(RateLimitPolicyTest, MultiTupleFanOutExceedingCapLogsWarningAndAborts) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key: a
        values: ["1", "2", "3", "4", "5", "6", "7", "8", "9"]
- extension:
    name: test.multi_tuple_producer
    typed_config:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        key: b
        values: ["1", "2", "3", "4", "5", "6", "7", "8"]
  )EOF";

  // 9 * 8 = 72 > Router::MaxDescriptorsPerPolicy (64).
  MultiTupleDescriptorFactory factory("test.multi_tuple_producer", {});
  Registry::InjectFactory<Envoy::RateLimit::DescriptorProducerFactory> registration(factory);
  setupTest(yaml);

  EXPECT_LOG_CONTAINS("warn", "exceeded maximum", {
    rate_limit_entry_->populateDescriptors(headers_, nullptr, stream_info_, "", descriptors_);
  });
  EXPECT_TRUE(descriptors_.empty());
}

class TestResponseConsumer : public Envoy::RateLimit::ResponseConsumer {
public:
  Envoy::RateLimit::ResponseConsumerResult
  consume(Envoy::RateLimit::OverallStatus overall_status,
          absl::Span<const Envoy::RateLimit::Descriptor> descriptors,
          absl::Span<const Envoy::RateLimit::DescriptorStatus> statuses, Http::RequestHeaderMap&,
          StreamInfo::StreamInfo&) const override {
    EXPECT_TRUE(statuses.empty() || statuses.size() == descriptors.size());
    if (overall_status == Envoy::RateLimit::OverallStatus::OverLimit) {
      return {Envoy::RateLimit::ResponseDecision::Allow, /*clear_route_cache=*/true};
    }
    return {};
  }
};

class TestResponseConsumerFactory : public Envoy::RateLimit::ResponseConsumerFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  std::string name() const override { return "test.response_consumer"; }
  absl::StatusOr<Envoy::RateLimit::ResponseConsumerPtr>
  createResponseConsumerFromProto(const Protobuf::Message&,
                                  Server::Configuration::CommonFactoryContext&) override {
    return std::make_unique<TestResponseConsumer>();
  }
};

TEST_F(RateLimitPolicyTest, ResponseConsumerFactoryInterface) {
  TestResponseConsumerFactory factory;
  EXPECT_EQ("envoy.rate_limit_response_consumers", factory.category());
  auto consumer_or =
      factory.createResponseConsumerFromProto(*factory.createEmptyConfigProto(), factory_context_);
  ASSERT_TRUE(consumer_or.ok());

  Envoy::RateLimit::DescriptorStatus status;
  EXPECT_EQ(Envoy::RateLimit::DescriptorStatus::Code::Unknown, status.code);
  EXPECT_FALSE(status.shadow_over_limit);
  EXPECT_FALSE(status.current_limit.has_value());
  EXPECT_FALSE(status.limit_remaining.has_value());
  EXPECT_FALSE(status.duration_until_reset.has_value());

  status.code = Envoy::RateLimit::DescriptorStatus::Code::OverLimit;
  status.limit_remaining = 0;
  status.duration_until_reset = std::chrono::milliseconds(500);

  descriptors_.push_back({{{"ai_target", "haiku"}}});
  const auto result = (*consumer_or)
                          ->consume(Envoy::RateLimit::OverallStatus::OverLimit, descriptors_,
                                    absl::MakeConstSpan(&status, 1), headers_, stream_info_);
  EXPECT_EQ(Envoy::RateLimit::ResponseDecision::Allow, result.decision);
  EXPECT_TRUE(result.clear_route_cache);

  const auto error_result = (*consumer_or)
                                ->consume(Envoy::RateLimit::OverallStatus::Error, descriptors_, {},
                                          headers_, stream_info_);
  EXPECT_EQ(Envoy::RateLimit::ResponseDecision::Default, error_result.decision);
  EXPECT_FALSE(error_result.clear_route_cache);
}

} // namespace
} // namespace RateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
