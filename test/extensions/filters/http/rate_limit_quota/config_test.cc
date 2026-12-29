#include <memory>
#include <string>

#include "envoy/extensions/filters/http/rate_limit_quota/v3/rate_limit_quota.pb.h"
#include "envoy/http/filter_factory.h"

#include "source/extensions/filters/http/rate_limit_quota/config.h"
#include "source/extensions/filters/http/rate_limit_quota/filter.h"
#include "source/extensions/filters/http/rate_limit_quota/filter_persistence.h"

#include "test/extensions/filters/http/rate_limit_quota/client_test_utils.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace RateLimitQuota {
namespace {

using StatusHelpers::HasStatus;

TEST(RateLimitQuotaFilterConfigTest, RateLimitQuotaFilterWithCorrectProto) {
  std::string filter_config_yaml = R"EOF(
  rlqs_server:
    envoy_grpc:
      cluster_name: "rate_limit_quota_server"
  domain: test
  bucket_matchers:
    matcher_list:
      matchers:
        # Assign requests with header['env'] set to 'staging' to the bucket { name: 'staging' }
        predicate:
          single_predicate:
            input:
              name: envoy.matching.inputs.request_headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: environment
            value_match:
              exact: staging
        on_match:
          action:
            name: rate_limit_quota
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaBucketSettings
              bucket_id_builder:
                bucket_id_builder:
                  "name":
                      string_value: "prod"
              reporting_interval: 60s
  )EOF";
  envoy::extensions::filters::http::rate_limit_quota::v3::RateLimitQuotaFilterConfig filter_config;
  TestUtility::loadFromYaml(filter_config_yaml, filter_config);

  // Handle the global client's creation by expecting the underlying async grpc
  // client creation. getOrThrow fails otherwise.
  auto mock_stream_client = std::make_unique<RateLimitTestClient>();
  mock_stream_client->expectClientCreationWithFactory();

  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));

  RateLimitQuotaFilterFactory factory;
  std::string stats_prefix = "test";
  auto cb_or = factory.createFilterFactoryFromProto(filter_config, stats_prefix,
                                                    mock_stream_client->context_);
  ASSERT_TRUE(cb_or.ok()) << cb_or.status();
  Http::FilterFactoryCb cb = std::move(cb_or).value();
  cb(filter_callback);

  GlobalTlsStores::clear();
}

TEST(RateLimitQuotaFilterConfigTest, RateLimitQuotaFilterWithInvalidMatcher) {
  std::string filter_config_yaml = R"EOF(
  rlqs_server:
    envoy_grpc:
      cluster_name: "rate_limit_quota_server"
  domain: test
  bucket_matchers:
    matcher_list:
      matchers:
        # Assign requests with header['env'] set to 'staging' to the bucket { name: 'staging' }
        predicate:
          single_predicate:
            input:
              name: input_not_found
              typed_config:
                "@type": type.googleapis.com/google.protobuf.StringValue
            value_match:
              exact: 3.14
        on_match:
          action:
            name: rate_limit_quota
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaBucketSettings
              bucket_id_builder:
                bucket_id_builder:
                  "name":
                      string_value: "prod"
              reporting_interval: 60s
  )EOF";
  envoy::extensions::filters::http::rate_limit_quota::v3::RateLimitQuotaFilterConfig filter_config;
  TestUtility::loadFromYaml(filter_config_yaml, filter_config);

  // Handle the global client's creation by expecting the underlying async grpc
  // client creation. getOrThrow fails otherwise.
  auto mock_stream_client = std::make_unique<RateLimitTestClient>();

  RateLimitQuotaFilterFactory factory;
  std::string stats_prefix = "test";
  EXPECT_THROW_WITH_REGEX(
      factory
          .createFilterFactoryFromProto(filter_config, stats_prefix, mock_stream_client->context_)
          .value(),
      EnvoyException, "Didn't find a registered implementation.*'input_not_found'");
}

TEST(RateLimitQuotaFilterConfigTest, RateLimitQuotaFilterWithInvalidGrpcClient) {
  std::string filter_config_yaml = R"EOF(
  rlqs_server:
    envoy_grpc:
      cluster_name: "rate_limit_quota_server"
  domain: test
  bucket_matchers:
    matcher_list:
      matchers:
        # Assign requests with header['env'] set to 'staging' to the bucket { name: 'staging' }
        predicate:
          single_predicate:
            input:
              name: envoy.matching.inputs.request_headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: environment
            value_match:
              exact: staging
        on_match:
          action:
            name: rate_limit_quota
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaBucketSettings
              bucket_id_builder:
                bucket_id_builder:
                  "name":
                      string_value: "prod"
              reporting_interval: 60s
  )EOF";
  envoy::extensions::filters::http::rate_limit_quota::v3::RateLimitQuotaFilterConfig filter_config;
  TestUtility::loadFromYaml(filter_config_yaml, filter_config);

  auto mock_stream_client = std::make_unique<RateLimitTestClient>();
  mock_stream_client->failClientCreationWithFactory();

  RateLimitQuotaFilterFactory factory;
  std::string stats_prefix = "test";
  auto cb_or = factory.createFilterFactoryFromProto(filter_config, stats_prefix,
                                                    mock_stream_client->context_);
  EXPECT_THAT(cb_or, HasStatus(absl::StatusCode::kInternal, "Mock client creation failure"));
}

using RateLimitQuotaOverride =
    envoy::extensions::filters::http::rate_limit_quota::v3::RateLimitQuotaOverride;

class RateLimitQuotaRouteConfigTest : public testing::Test {
protected:
  absl::StatusOr<Router::RouteSpecificFilterConfigConstSharedPtr>
  createRouteConfig(const std::string& yaml) {
    RateLimitQuotaOverride override_config;
    TestUtility::loadFromYaml(yaml, override_config);
    return factory_.createRouteSpecificFilterConfig(override_config, context_,
                                                    context_.messageValidationVisitor());
  }

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  RateLimitQuotaFilterFactory factory_;
};

TEST_F(RateLimitQuotaRouteConfigTest, BucketMatchers) {
  auto config_or = createRouteConfig(R"EOF(
  bucket_matchers:
    on_no_match:
      action:
        name: rate_limit_quota
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaBucketSettings
          bucket_id_builder:
            bucket_id_builder:
              name:
                string_value: route
          reporting_interval: 60s
  )EOF");
  ASSERT_OK(config_or);
  const auto* config = dynamic_cast<const RateLimitQuotaPerRouteConfig*>(config_or->get());
  ASSERT_NE(config, nullptr);
  EXPECT_NE(config->matcher(), nullptr);
}

TEST_F(RateLimitQuotaRouteConfigTest, EmptyOverrideInheritsBucketMatchers) {
  auto config_or = createRouteConfig("{}");
  ASSERT_OK(config_or);
  const auto* config = dynamic_cast<const RateLimitQuotaPerRouteConfig*>(config_or->get());
  ASSERT_NE(config, nullptr);
  EXPECT_EQ(config->matcher(), nullptr);
}

// No config makes Envoy reject the override, or ignore it if it is marked optional.
TEST_F(RateLimitQuotaRouteConfigTest, DomainIsNotSupported) {
  auto config_or = createRouteConfig("domain: other");
  ASSERT_OK(config_or);
  EXPECT_EQ(*config_or, nullptr);
}

TEST_F(RateLimitQuotaRouteConfigTest, InvalidBucketMatchers) {
  EXPECT_THROW_WITH_REGEX(createRouteConfig(R"EOF(
  bucket_matchers:
    matcher_list:
      matchers:
        predicate:
          single_predicate:
            input:
              name: input_not_found
              typed_config:
                "@type": type.googleapis.com/google.protobuf.StringValue
            value_match:
              exact: staging
        on_match:
          action:
            name: rate_limit_quota
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaBucketSettings
              reporting_interval: 60s
  )EOF")
                              .IgnoreError(),
                          EnvoyException,
                          "Didn't find a registered implementation.*'input_not_found'");
}

} // namespace
} // namespace RateLimitQuota
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
