#include <chrono>
#include <memory>
#include <string>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/extensions/filters/http/rate_limit_quota/v3/rate_limit_quota.pb.h"
#include "envoy/http/filter_factory.h"
#include "envoy/type/v3/ratelimit_strategy.pb.h"

#include "source/extensions/filters/http/rate_limit_quota/config.h"
#include "source/extensions/filters/http/rate_limit_quota/filter_persistence.h"
#include "source/extensions/filters/http/rate_limit_quota/quota_bucket_cache.h"

#include "test/extensions/filters/http/rate_limit_quota/client_test_utils.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/logging.h"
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

TEST(RateLimitQuotaFilterConfigTest, RateLimitQuotaFilterWithReportingInterval) {
  std::string filter_config_yaml = R"EOF(
  rlqs_server:
    envoy_grpc:
      cluster_name: "rate_limit_quota_server"
  domain: test
  reporting_interval: 1s
  bucket_matchers:
    matcher_list:
      matchers:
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

  // Fetch the TLS store (and RLQS client) that the factory just created. A
  // different interval is passed here, so the existing client's interval is
  // kept and a warning is logged.
  envoy::config::core::v3::GrpcService grpc_service;
  grpc_service.mutable_envoy_grpc()->set_cluster_name("rate_limit_quota_server");
  absl::StatusOr<std::shared_ptr<GlobalTlsStores::TlsStore>> tls_store_or;
  EXPECT_LOG_CONTAINS("warn", "Ignoring reporting_interval (30000ms)",
                      tls_store_or = GlobalTlsStores::getTlsStore(
                          Grpc::GrpcServiceConfigWithHashKey(grpc_service),
                          mock_stream_client->context_.server_factory_context_,
                          "rate_limit_quota_server", "test", std::chrono::seconds(30)));
  ASSERT_TRUE(tls_store_or.ok()) << tls_store_or.status();
  std::shared_ptr<GlobalTlsStores::TlsStore> tls_store = std::move(tls_store_or.value());
  ASSERT_NE(tls_store->global_client, nullptr);

  // The first bucket creation starts the usage reporting timer, which must use
  // the configured filter-level reporting_interval rather than the default.
  mock_stream_client->expectStreamCreation(1);
  mock_stream_client->expectTimerCreations(std::chrono::seconds(1));
  EXPECT_CALL(mock_stream_client->stream_, sendMessageRaw_(_, false)).Times(testing::AnyNumber());

  BucketId bucket_id;
  (*bucket_id.mutable_bucket())["name"] = "prod";
  BucketAction default_action;
  default_action.mutable_quota_assignment_action()->mutable_rate_limit_strategy()->set_blanket_rule(
      envoy::type::v3::RateLimitStrategy::ALLOW_ALL);
  tls_store->global_client->createBucket(bucket_id, hashBucketId(bucket_id), default_action,
                                         nullptr, std::chrono::milliseconds::zero(), true);

  ASSERT_NE(mock_stream_client->timer_, nullptr);
  EXPECT_TRUE(mock_stream_client->timer_->enabled_);

  // Destroy the client while the mocked stream is still alive.
  tls_store.reset();
  cb = nullptr;
  mock_stream_client->dispatcher_->clearDeferredDeleteList();
  GlobalTlsStores::clear();
}

TEST(RateLimitQuotaFilterConfigTest, RateLimitQuotaFilterWithTooShortReportingInterval) {
  std::string filter_config_yaml = R"EOF(
  rlqs_server:
    envoy_grpc:
      cluster_name: "rate_limit_quota_server"
  domain: test
  reporting_interval: 0.05s
  bucket_matchers:
    matcher_list:
      matchers:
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

  RateLimitQuotaFilterFactory factory;
  std::string stats_prefix = "test";
  EXPECT_THROW_WITH_REGEX(
      factory
          .createFilterFactoryFromProto(filter_config, stats_prefix, mock_stream_client->context_)
          .value(),
      EnvoyException, "Proto constraint validation failed.*ReportingInterval");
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

} // namespace
} // namespace RateLimitQuota
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
