#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/filters/http/ratelimit/v3/rate_limit.pb.h"
#include "envoy/service/ratelimit/v3/rls.pb.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/type/v3/ratelimit_unit.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/empty_string.h"
#include "source/common/http/context_impl.h"
#include "source/common/http/headers.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/extensions/filters/http/ratelimit/ratelimit.h"

#include "test/extensions/filters/common/ratelimit/mocks.h"
#include "test/extensions/filters/common/ratelimit/utils.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/ratelimit/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/printers.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Not;
using testing::Return;
using testing::SetArgReferee;
using testing::WithArgs;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace RateLimitFilter {
namespace {

class HttpRateLimitFilterTest : public testing::Test {
public:
  HttpRateLimitFilterTest() {
    ON_CALL(factory_context_.runtime_loader_.snapshot_,
            featureEnabled("ratelimit.http_filter_enabled", 100))
        .WillByDefault(Return(true));
    ON_CALL(factory_context_.runtime_loader_.snapshot_,
            featureEnabled("ratelimit.http_filter_enforcing", 100))
        .WillByDefault(Return(true));
    ON_CALL(factory_context_.runtime_loader_.snapshot_,
            featureEnabled("ratelimit.test_key.http_filter_enabled", 100))
        .WillByDefault(Return(true));
  }

  void setUpTest(const std::string& yaml, const std::string& route_config_yaml = "") {
    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config{};
    TestUtility::loadFromYaml(yaml, proto_config);

    auto status = absl::OkStatus();
    config_ = std::make_shared<FilterConfig>(
        proto_config, factory_context_.local_info_, *factory_context_.store_.rootScope(),
        factory_context_.runtime_loader_, factory_context_, status);
    EXPECT_OK(status);

    client_ = new Filters::Common::RateLimit::MockClient();
    filter_ = std::make_unique<Filter>(config_, Filters::Common::RateLimit::ClientPtr{client_});
    filter_->setDecoderFilterCallbacks(filter_callbacks_);
    filter_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.clear();
    filter_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.emplace_back(
        route_rate_limit_);
    filter_callbacks_.route_->virtual_host_->rate_limit_policy_.rate_limit_policy_entry_.clear();
    filter_callbacks_.route_->virtual_host_->rate_limit_policy_.rate_limit_policy_entry_
        .emplace_back(vh_rate_limit_);

    if (!route_config_yaml.empty()) {
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
      TestUtility::loadFromYaml(route_config_yaml, settings);
      absl::Status creation_status = absl::OkStatus();
      route_config_ =
          std::make_shared<FilterConfigPerRoute>(factory_context_, settings, creation_status);
      EXPECT_OK(creation_status);

      ON_CALL(filter_callbacks_, perFilterConfigs())
          .WillByDefault(Return(Router::RouteSpecificFilterConfigs{route_config_.get()}));
    }
  }

  const std::string fail_close_config_ = R"EOF(
  domain: foo
  failure_mode_deny: true
  )EOF";

  const std::string fail_close_with_custom_status_code_config_ = R"EOF(
  domain: foo
  failure_mode_deny: true
  status_on_error:
    code: 503
  )EOF";

  const std::string enable_x_ratelimit_headers_config_ = R"EOF(
  domain: foo
  enable_x_ratelimit_headers: DRAFT_VERSION_03
  )EOF";

  const std::string enable_retry_after_header_config_ = R"EOF(
  domain: foo
  enable_retry_after_header: true
  )EOF";

  const std::string enable_retry_after_header_with_custom_status_config_ = R"EOF(
  domain: foo
  enable_retry_after_header: true
  rate_limited_status:
    code: 503
  )EOF";

  const std::string enable_retry_after_header_not_enforced_config_ = R"EOF(
  domain: foo
  enable_retry_after_header: true
  filter_enforced:
    runtime_key: test_enforced
    default_value:
      numerator: 0
      denominator: HUNDRED
  )EOF";

  const std::string disable_x_envoy_ratelimited_header_config_ = R"EOF(
  domain: foo
  disable_x_envoy_ratelimited_header: true
  )EOF";

  const std::string filter_config_ = R"EOF(
  domain: foo
  )EOF";

  const std::string rate_limited_status_config_ = R"EOF(
  domain: foo
  rate_limited_status:
    code: 503
  )EOF";

  const std::string invalid_rate_limited_status_config_ = R"EOF(
  domain: foo
  rate_limited_status:
    code: 200
  )EOF";

  const std::string stat_prefix_config_ = R"EOF(
  domain: foo
  stat_prefix: with_stat_prefix
  )EOF";

  const std::string filter_config_with_filter_enabled_ = R"EOF(
  domain: foo
  filter_enabled:
    runtime_key: test_enabled
    default_value:
      numerator: 30
      denominator: HUNDRED
  )EOF";

  const std::string filter_config_with_filter_enforced_ = R"EOF(
    domain: foo
    filter_enforced:
      runtime_key: test_enforced
      default_value:
        numerator: 50
        denominator: HUNDRED
    )EOF";

  const std::string failure_mode_runtime_zero_percent_config_ = R"EOF(
  domain: foo
  rate_limit_service:
    grpc_service:
      envoy_grpc:
        cluster_name: ratelimit
      timeout: 0.25s
  failure_mode_deny_percent:
    runtime_key: test.ratelimit.failure_mode_deny_percent
    default_value:
      numerator: 0
      denominator: HUNDRED
  )EOF";

  const std::string failure_mode_runtime_hundred_percent_config_ = R"EOF(
  domain: foo
  rate_limit_service:
    grpc_service:
      envoy_grpc:
        cluster_name: ratelimit
      timeout: 0.25s
  failure_mode_deny_percent:
    runtime_key: test.ratelimit.failure_mode_deny_percent
    default_value:
      numerator: 100
      denominator: HUNDRED
  )EOF";

  const std::string inlined_rate_limit_actions_config_ = R"EOF(
  domain: "bar"
  rate_limits:
  - actions:
    - request_headers:
        header_name: "x-header-name"
        descriptor_key: "header-name"
  - actions:
    - generic_key:
        descriptor_value: "generic-key"
    apply_on_stream_done: true
  )EOF";

  // Stream-done descriptor whose hits_addend is resolved from a response header. The response is
  // only available at encode time, so this exercises the response-header threading into the
  // stream-done (onDestroy) descriptor population.
  const std::string inlined_rate_limit_response_hits_addend_config_ = R"EOF(
  domain: "bar"
  rate_limits:
  - actions:
    - request_headers:
        header_name: "x-header-name"
        descriptor_key: "header-name"
  - actions:
    - generic_key:
        descriptor_value: "generic-key"
    hits_addend:
      format: "%RESP(x-actual-cost)%"
    apply_on_stream_done: true
  )EOF";

  Filters::Common::RateLimit::MockClient* client_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> filter_callbacks_;
  Stats::StatNamePool pool_{filter_callbacks_.clusterInfo()->statsScope().symbolTable()};
  Stats::StatName ratelimit_ok_{pool_.add("ratelimit.ok")};
  Stats::StatName ratelimit_error_{pool_.add("ratelimit.error")};
  Stats::StatName ratelimit_failure_mode_allowed_{pool_.add("ratelimit.failure_mode_allowed")};
  Stats::StatName ratelimit_over_limit_{pool_.add("ratelimit.over_limit")};
  Stats::StatName ratelimit_shadow_over_limit_{pool_.add("ratelimit.shadow_over_limit")};
  Stats::StatName upstream_rq_4xx_{pool_.add("upstream_rq_4xx")};
  Stats::StatName upstream_rq_429_{pool_.add("upstream_rq_429")};
  Stats::StatName upstream_rq_5xx_{pool_.add("upstream_rq_5xx")};
  Stats::StatName upstream_rq_503_{pool_.add("upstream_rq_503")};
  Filters::Common::RateLimit::RequestCallbacks* request_callbacks_{};
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestRequestTrailerMapImpl request_trailers_;
  Http::TestResponseHeaderMapImpl response_headers_;
  Http::TestResponseTrailerMapImpl response_trailers_;
  Buffer::OwnedImpl data_;
  Buffer::OwnedImpl response_data_;
  FilterConfigSharedPtr config_;
  FilterConfigPerRouteSharedPtr route_config_;
  std::unique_ptr<Filter> filter_;
  NiceMock<Router::MockRateLimitPolicyEntry> route_rate_limit_;
  NiceMock<Router::MockRateLimitPolicyEntry> vh_rate_limit_;
  std::vector<RateLimit::Descriptor> descriptor_{{{{"descriptor_key", "descriptor_value"}}}};
  std::vector<RateLimit::Descriptor> descriptor_two_{{{{"key", "value"}}}};
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
};

TEST_F(HttpRateLimitFilterTest, NoRoute) {
  setUpTest(filter_config_);

  EXPECT_CALL(*filter_callbacks_.route_, routeEntry()).WillOnce(Return(nullptr));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  Http::MetadataMap metadata_map{{"metadata", "metadata"}};
  EXPECT_EQ(Http::FilterMetadataStatus::Continue, filter_->encodeMetadata(metadata_map));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, NoCluster) {
  setUpTest(filter_config_);

  filter_callbacks_.cluster_info_ = nullptr;

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, NoApplicableRateLimit) {
  setUpTest(filter_config_);

  filter_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.clear();
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, NoDescriptor) {
  setUpTest(filter_config_);

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _));
  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, RuntimeDisabled) {
  setUpTest(filter_config_);

  EXPECT_CALL(factory_context_.runtime_loader_.snapshot_,
              featureEnabled("ratelimit.http_filter_enabled", 100))
      .WillOnce(Return(false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, RuntimeDisabledFromFilterConfig) {
  setUpTest(filter_config_with_filter_enabled_);

  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled(absl::string_view("test_enabled"),
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(30))))
      .WillOnce(testing::Return(false));

  // Explicit configuration in the filter config should override the default runtime key.
  EXPECT_CALL(factory_context_.runtime_loader_.snapshot_,
              featureEnabled("ratelimit.http_filter_enabled", 100))
      .Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, OkResponse) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  request_headers_.addCopy(Http::Headers::get().RequestId, "requestid");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  Http::MetadataMap metadata_map{{"metadata", "metadata"}};
  EXPECT_EQ(Http::FilterMetadataStatus::Continue, filter_->decodeMetadata(metadata_map));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithShadowModeDescriptor) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);
  auto descriptor_statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(2);
  (*descriptor_statuses)[1].set_shadow_over_limit(true);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK,
                               std::move(descriptor_statuses), nullptr, nullptr, "", nullptr);

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_shadow_over_limit_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithAdditionalHitsAddend) {
  setUpTest(filter_config_);
  InSequence s;

  filter_callbacks_.stream_info_.filter_state_->setData(
      "envoy.ratelimit.hits_addend", std::make_unique<StreamInfo::UInt32AccessorImpl>(5));
  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(vh_rate_limit_, applyOnStreamDone()).WillRepeatedly(Return(true));
  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 5))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  request_headers_.addCopy(Http::Headers::get().RequestId, "requestid");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  Http::MetadataMap metadata_map{{"metadata", "metadata"}};
  EXPECT_EQ(Http::FilterMetadataStatus::Continue, filter_->decodeMetadata(metadata_map));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());

  // Test the behavior for the apply_on_stream_done flag.
  testing::Mock::VerifyAndClearExpectations(client_);
  testing::Mock::VerifyAndClearExpectations(&filter_callbacks_);
  testing::Mock::VerifyAndClearExpectations(
      &filter_callbacks_.route_->route_entry_.rate_limit_policy_);
  testing::Mock::VerifyAndClearExpectations(&route_rate_limit_);
  testing::Mock::VerifyAndClearExpectations(&vh_rate_limit_);
  filter_callbacks_.stream_info_.filter_state_->setData(
      // Ensures that addend can be set differently than the request path.
      "envoy.ratelimit.hits_addend", std::make_unique<StreamInfo::UInt32AccessorImpl>(100));
  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(vh_rate_limit_, applyOnStreamDone()).WillRepeatedly(Return(true));
  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_two_));
  EXPECT_CALL(*client_, limit(_, "foo", testing::ContainerEq(descriptor_two_), _, _, 100))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithHitsAddendFilterState) {
  setUpTest(filter_config_);
  InSequence s;

  filter_callbacks_.stream_info_.filter_state_->setData(
      "envoy.ratelimit.hits_addend", std::make_unique<StreamInfo::UInt32AccessorImpl>(10));
  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(vh_rate_limit_, applyOnStreamDone()).WillRepeatedly(Return(true));
  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 10))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  request_headers_.addCopy(Http::Headers::get().RequestId, "requestid");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithHeaders) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  request_headers_.addCopy(Http::Headers::get().RequestId, "requestid");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);

  Http::HeaderMapPtr request_headers_to_add{
      new Http::TestRequestHeaderMapImpl{{"x-rls-rate-limited", "true"}}};
  Http::HeaderMapPtr rl_headers{new Http::TestResponseHeaderMapImpl{
      {"x-ratelimit-limit", "1000"}, {"x-ratelimit-remaining", "500"}}};

  request_callbacks_->complete(
      Filters::Common::RateLimit::LimitStatus::OK, nullptr,
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl(*rl_headers)},
      Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl(*request_headers_to_add)}, "",
      nullptr);
  Http::TestResponseHeaderMapImpl expected_headers(*rl_headers);
  Http::TestResponseHeaderMapImpl response_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_EQ(true, (expected_headers == response_headers));

  EXPECT_THAT(*request_headers_to_add, IsSubsetOfHeaders(request_headers_));
  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithFilterHeaders) {
  setUpTest(enable_x_ratelimit_headers_config_);
  InSequence s;

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  request_headers_.addCopy(Http::Headers::get().RequestId, "requestid");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);

  auto descriptor_statuses = {
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);

  Http::TestResponseHeaderMapImpl expected_headers{
      {"x-ratelimit-limit", "1, 1;w=60;name=\"first\", 4;w=3600;name=\"second\""},
      {"x-ratelimit-remaining", "2"},
      {"x-ratelimit-reset", "3"}};
  Http::TestResponseHeaderMapImpl response_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_THAT(response_headers, HeaderMapEqualRef(&expected_headers));
  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, ImmediateOkResponse) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, ImmediateErrorResponse) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                           nullptr, "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ErrorResponse) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ErrorResponseWithFailureModeAllowOff) {
  setUpTest(fail_close_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&](const Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.getStatusValue(),
                  std::to_string(enumToInt(Http::Code::InternalServerError)));
      });

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
  EXPECT_EQ("rate_limiter_error", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, ErrorResponseWithFailureModeAllowOffAndCustomStatusOn) {
  setUpTest(fail_close_with_custom_status_code_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&](const Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.getStatusValue(),
                  std::to_string(enumToInt(Http::Code::ServiceUnavailable)));
      });

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
  EXPECT_EQ("rate_limiter_error", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponse) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithShadowModeDescriptor) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  auto descriptor_statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(2);
  (*descriptor_statuses)[1].set_shadow_over_limit(true);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses), nullptr, nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_shadow_over_limit_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithDynamicMetadata) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  Filters::Common::RateLimit::DynamicMetadataPtr dynamic_metadata =
      std::make_unique<Protobuf::Struct>();
  auto* fields = dynamic_metadata->mutable_fields();
  (*fields)["name"] = ValueUtil::stringValue("my-limit");
  (*fields)["x"] = ValueUtil::numberValue(3);
  EXPECT_CALL(filter_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([&dynamic_metadata](const std::string& ns,
                                    const Protobuf::Struct& returned_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.ratelimit");
        EXPECT_TRUE(TestUtility::protoEqual(returned_dynamic_metadata, *dynamic_metadata));
      });

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", std::move(dynamic_metadata));

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithCustomDynamicMetadataNamespace) {
  const std::string filter_config_with_custom_metadata_namespace = R"EOF(
  domain: foo
  metadata_namespace: custom.namespace
  )EOF";

  setUpTest(filter_config_with_custom_metadata_namespace);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  Filters::Common::RateLimit::DynamicMetadataPtr dynamic_metadata =
      std::make_unique<Protobuf::Struct>();
  auto* fields = dynamic_metadata->mutable_fields();
  (*fields)["name"] = ValueUtil::stringValue("my-limit");
  (*fields)["x"] = ValueUtil::numberValue(3);
  EXPECT_CALL(filter_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([&dynamic_metadata](const std::string& ns,
                                    const Protobuf::Struct& returned_dynamic_metadata) {
        EXPECT_EQ(ns, "custom.namespace");
        EXPECT_TRUE(TestUtility::protoEqual(returned_dynamic_metadata, *dynamic_metadata));
      });

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", std::move(dynamic_metadata));

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithHeaders) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::HeaderMapPtr rl_headers{new Http::TestResponseHeaderMapImpl{
      {"x-ratelimit-limit", "1000"}, {"x-ratelimit-remaining", "0"}, {"retry-after", "33"}}};
  Http::TestResponseHeaderMapImpl expected_headers(*rl_headers);
  expected_headers.addCopy(":status", "429");
  expected_headers.addCopy("x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True);

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  Http::HeaderMapPtr request_headers_to_add{
      new Http::TestRequestHeaderMapImpl{{"x-rls-rate-limited", "true"}}};

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl(*rl_headers)};
  Http::RequestHeaderMapPtr uh{new Http::TestRequestHeaderMapImpl(*request_headers_to_add)};
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), std::move(uh), "", nullptr);

  EXPECT_THAT(*request_headers_to_add, Not(IsSubsetOfHeaders(request_headers_)));
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithBody) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  const std::string response_body = "this is a custom over limit response body.";
  const std::string content_length = std::to_string(response_body.length());
  Http::HeaderMapPtr rl_headers{new Http::TestResponseHeaderMapImpl{
      {"x-ratelimit-limit", "1000"}, {"x-ratelimit-remaining", "0"}, {"retry-after", "33"}}};
  Http::TestResponseHeaderMapImpl expected_headers{};
  // We construct the expected_headers map in careful order, because HeaderMapEqualRef below
  // compares two header maps in order. In practice, content-length and content-type headers
  // are added before additional ratelimit headers and the final x-envoy-ratelimited header.
  expected_headers.addCopy(":status", "429");
  expected_headers.addCopy("content-length", std::string(content_length));
  expected_headers.addCopy("content-type", "text/plain");
  expected_headers.copyFrom(*rl_headers);
  expected_headers.addCopy("x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True);

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(filter_callbacks_, encodeData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    EXPECT_EQ(data.toString(), response_body);
  });

  Http::HeaderMapPtr request_headers_to_add{
      new Http::TestRequestHeaderMapImpl{{"x-rls-rate-limited", "true"}}};

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl(*rl_headers)};
  Http::RequestHeaderMapPtr uh{new Http::TestRequestHeaderMapImpl(*request_headers_to_add)};
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), std::move(uh), response_body, nullptr);

  EXPECT_THAT(*request_headers_to_add, Not(IsSubsetOfHeaders(request_headers_)));
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithBodyAndContentType) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  const std::string response_body = R"EOF(
  { "message": "this is a custom over limit response body as json.", "retry-after": "33" }
  )EOF";
  const std::string content_length = std::to_string(response_body.length());
  Http::HeaderMapPtr rl_headers{
      new Http::TestResponseHeaderMapImpl{{"content-type", "application/json"},
                                          {"x-ratelimit-limit", "1000"},
                                          {"x-ratelimit-remaining", "0"},
                                          {"retry-after", "33"}}};
  Http::TestResponseHeaderMapImpl expected_headers{};
  // We construct the expected_headers map in careful order, because HeaderMapEqualRef below
  // compares two header maps in order. In practice, content-length and content-type headers
  // are added before additional ratelimit headers and the final x-envoy-ratelimited header.
  // Additionally, we skip explicitly adding content-type here because it's already part of
  // `rl_headers` above.
  expected_headers.addCopy(":status", "429");
  expected_headers.addCopy("content-length", std::string(content_length));
  expected_headers.copyFrom(*rl_headers);
  expected_headers.addCopy("x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True);

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(filter_callbacks_, encodeData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    EXPECT_EQ(data.toString(), response_body);
  });

  Http::HeaderMapPtr request_headers_to_add{
      new Http::TestRequestHeaderMapImpl{{"x-rls-rate-limited", "true"}}};

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl(*rl_headers)};
  Http::RequestHeaderMapPtr uh{new Http::TestRequestHeaderMapImpl(*request_headers_to_add)};
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), std::move(uh), response_body, nullptr);

  EXPECT_THAT(*request_headers_to_add, Not(IsSubsetOfHeaders(request_headers_)));
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithFilterHeaders) {
  setUpTest(enable_x_ratelimit_headers_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True},
      {"x-ratelimit-limit", "1, 1;w=60;name=\"first\", 4;w=3600;name=\"second\""},
      {"x-ratelimit-remaining", "2"},
      {"x-ratelimit-reset", "3"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  auto descriptor_statuses = {
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithRetryAfterHeader) {
  setUpTest(enable_retry_after_header_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True},
      {"retry-after", "6"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  descriptor_statuses[1].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, LimitResponsePreservesRlsRetryAfterHeader) {
  setUpTest(enable_retry_after_header_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(ContainsHeader("retry-after", "5"), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 0, 60)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  Http::ResponseHeaderMapPtr rls_headers{new Http::TestResponseHeaderMapImpl{{"retry-after", "5"}}};

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), std::move(rls_headers), nullptr,
                               "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, OkResponseWithoutRetryAfterHeader) {
  setUpTest(enable_retry_after_header_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 1, 6)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_TRUE(response_headers_.get(Http::LowerCaseString("retry-after")).empty());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithoutRetryAfterHeaderByDefault) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 0, 6)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithoutRetryAfterHeaderForNon429Status) {
  setUpTest(enable_retry_after_header_with_custom_status_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "503"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 0, 6)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithoutRetryAfterHeaderWhenNotEnforced) {
  setUpTest(enable_retry_after_header_not_enforced_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled(absl::string_view("test_enforced"),
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0))))
      .WillOnce(Return(false));
  EXPECT_CALL(filter_callbacks_, continueDecoding());

  Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 0, 6)};
  descriptor_statuses[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_TRUE(response_headers_.get(Http::LowerCaseString("retry-after")).empty());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithFilterHeadersButPerDescripterDisabled) {
  setUpTest(enable_x_ratelimit_headers_config_);
  InSequence s;

  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::OFF;
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  auto descriptor_statuses = {
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithoutFilterHeadersButPerDescripterEnabled) {
  setUpTest(filter_config_);
  InSequence s;

  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::DRAFT_VERSION_03;
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True},
      {"x-ratelimit-limit", "1, 1;w=60;name=\"first\""},
      {"x-ratelimit-remaining", "2"},
      {"x-ratelimit-reset", "3"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  auto descriptor_statuses = {
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  auto descriptor_statuses_ptr =
      std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(descriptor_statuses);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(descriptor_statuses_ptr), nullptr, nullptr, "", nullptr);
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithoutEnvoyRateLimitedHeader) {
  setUpTest(disable_x_envoy_ratelimited_header_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "429"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseRuntimeDisabled) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(factory_context_.runtime_loader_.snapshot_,
              featureEnabled("ratelimit.http_filter_enforcing", 100))
      .WillOnce(Return(false));
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseRuntimeDisabledFromFilterConfig) {
  setUpTest(filter_config_with_filter_enforced_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled(absl::string_view("test_enforced"),
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(50))))
      .WillOnce(testing::Return(false));

  // Explicit configuration in the filter config should override the default runtime key.
  EXPECT_CALL(factory_context_.runtime_loader_.snapshot_,
              featureEnabled("ratelimit.http_filter_enforcing", 100))
      .Times(0);

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithRateLimitedStatus) {
  setUpTest(rate_limited_status_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_5xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_503_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, LimitResponseWithInvalidRateLimitedStatus) {
  setUpTest(invalid_rate_limited_status_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, ResetDuringCall) {
  setUpTest(filter_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(*client_, cancel());
  filter_->onDestroy();
}

TEST_F(HttpRateLimitFilterTest, RouteRateLimitDisabledForRouteKey) {
  route_rate_limit_.disable_key_ = "test_key";
  setUpTest(filter_config_);

  ON_CALL(factory_context_.runtime_loader_.snapshot_,
          featureEnabled("ratelimit.test_key.http_filter_enabled", 100))
      .WillByDefault(Return(false));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, VirtualHostRateLimitDisabledForRouteKey) {
  vh_rate_limit_.disable_key_ = "test_vh_key";
  setUpTest(filter_config_);

  ON_CALL(factory_context_.runtime_loader_.snapshot_,
          featureEnabled("ratelimit.test_vh_key.http_filter_enabled", 100))
      .WillByDefault(Return(false));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, IncorrectRequestType) {
  std::string internal_filter_config = R"EOF(
  {
    "domain": "foo",
    "request_type" : "internal"
  }
  )EOF";
  setUpTest(internal_filter_config);

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  std::string external_filter_config = R"EOF(
  {
    "domain": "foo",
    "request_type" : "external"
  }
  )EOF";
  setUpTest(external_filter_config);
  Http::TestRequestHeaderMapImpl request_headers{{"x-envoy-internal", "true"}};

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
}

TEST_F(HttpRateLimitFilterTest, InternalRequestType) {
  std::string internal_filter_config = R"EOF(
  {
    "domain": "foo",
    "request_type" : "internal"
  }
  )EOF";
  setUpTest(internal_filter_config);
  Http::TestRequestHeaderMapImpl request_headers{{"x-envoy-internal", "true"}};
  InSequence s;

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, ExternalRequestType) {

  std::string external_filter_config = R"EOF(
  {
    "domain": "foo",
    "request_type" : "external"
  }
  )EOF";
  setUpTest(external_filter_config);
  Http::TestRequestHeaderMapImpl request_headers{{"x-envoy-internal", "false"}};
  InSequence s;

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, DEPRECATED_FEATURE_TEST(ExcludeVirtualHost)) {
  std::string external_filter_config = R"EOF(
  {
    "domain": "foo"
  }
  )EOF";
  setUpTest(external_filter_config);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.clear_vh_rate_limits();
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(false));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the route rate limit is used when VhRateLimitsOptions::OVERRIDE and route rate limit
// is set
TEST_F(HttpRateLimitFilterTest, OverrideVHRateLimitOptionWithRouteRateLimitSet) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::OVERRIDE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(false));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::OVERRIDE is set and
// route rate limit is empty
TEST_F(HttpRateLimitFilterTest, OverrideVHRateLimitOptionWithoutRouteRateLimit) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::OVERRIDE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(true));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::INCLUDE is set and route
// rate limit is empty
TEST_F(HttpRateLimitFilterTest, IncludeVHRateLimitOptionWithOnlyVHRateLimitSet) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::INCLUDE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_two_));

  EXPECT_CALL(*client_,
              limit(_, "foo",
                    testing::ContainerEq(std::vector<RateLimit::Descriptor>{{{{"key", "value"}}}}),
                    _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::INCLUDE and route rate
// limit is set
TEST_F(HttpRateLimitFilterTest, IncludeVHRateLimitOptionWithRouteAndVHRateLimitSet) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::INCLUDE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_two_));

  EXPECT_CALL(*client_,
              limit(_, "foo",
                    testing::ContainerEq(std::vector<RateLimit::Descriptor>{{{{"key", "value"}}}}),
                    _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the route rate limit is used when VhRateLimitsOptions::IGNORE and route rate limit is
// set
TEST_F(HttpRateLimitFilterTest, IgnoreVHRateLimitOptionWithRouteRateLimitSet) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::IGNORE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that no rate limit is used when VhRateLimitsOptions::IGNORE is set and route rate limit
// empty
TEST_F(HttpRateLimitFilterTest, IgnoreVHRateLimitOptionWithOutRouteRateLimit) {
  setUpTest(filter_config_);
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_vh_rate_limits(
      envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute::IGNORE);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(filter_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      0, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

// Tests that the domain is properly overridden when set at the per-route level
TEST_F(HttpRateLimitFilterTest, PerRouteDomainSet) {
  setUpTest(filter_config_);
  const std::string per_route_domain = "bar";
  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute settings;
  settings.set_domain(per_route_domain);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute per_route_config_(factory_context_, settings, creation_status);
  EXPECT_OK(creation_status);

  EXPECT_CALL(filter_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(filter_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(*filter_callbacks_.route_, perFilterConfigs(_))
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&per_route_config_}));

  EXPECT_CALL(*client_, limit(_, per_route_domain,
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        callbacks.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr,
                           "", nullptr);
      }));

  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(response_headers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(response_data_, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));

  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
}

TEST_F(HttpRateLimitFilterTest, DEPRECATED_FEATURE_TEST(ConfigValueTest)) {
  std::string stage_filter_config = R"EOF(
  {
    "domain": "foo",
    "stage": 5,
    "request_type" : "internal"
  }
  )EOF";

  setUpTest(stage_filter_config);

  EXPECT_EQ(5UL, config_->stage());
  EXPECT_EQ("foo", config_->domain());
  EXPECT_EQ(FilterRequestType::Internal, config_->requestType());
}

TEST_F(HttpRateLimitFilterTest, DefaultConfigValueTest) {
  std::string stage_filter_config = R"EOF(
  {
    "domain": "foo"
  }
  )EOF";

  setUpTest(stage_filter_config);

  EXPECT_EQ(0UL, config_->stage());
  EXPECT_EQ("foo", config_->domain());
  EXPECT_EQ(FilterRequestType::Both, config_->requestType());
}

// Test that defining stat_prefix appends an additional prefix to the emitted statistics names.
TEST_F(HttpRateLimitFilterTest, StatsWithPrefix) {
  const std::string stat_prefix = "with_stat_prefix";
  const std::string over_limit_counter_name_with_prefix =
      absl::StrCat("ratelimit.", stat_prefix, ".over_limit");
  const std::string over_limit_counter_name_without_prefix = "ratelimit.over_limit";

  setUpTest(stat_prefix_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::ResponseHeaderMapPtr h{new Http::TestResponseHeaderMapImpl()};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::move(h), nullptr, "", nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString(over_limit_counter_name_with_prefix)
                    .value());

  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString(over_limit_counter_name_without_prefix)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST(ObjectFactory, HitsAddend) {
  const std::string name = "envoy.ratelimit.hits_addend";
  auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(name);
  ASSERT_NE(nullptr, factory);
  EXPECT_EQ(name, factory->name());
  const std::string hits_addend = std::to_string(1234);
  auto object = factory->createFromBytes(hits_addend);
  ASSERT_NE(nullptr, object);
  EXPECT_EQ(hits_addend, object->serializeAsString());
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimits) {
  const std::string route_config_yaml = R"EOF(
  domain: "bar"
  rate_limits:
  - actions:
    - request_headers:
        header_name: "x-header-name"
        descriptor_key: "header-name"
    hits_addend:
      format: "%REQ(x-test-hits-addend)%"
    )EOF";
  setUpTest(filter_config_, route_config_yaml);

  request_headers_.addCopy("x-header-name", "header-value");
  request_headers_.addCopy("x-test-hits-addend", "1234");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
        EXPECT_EQ(1234, descriptors[0].hits_addend_.value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimitsAndOnStreamDone) {
  const std::string route_config_yaml = R"EOF(
  domain: "bar"
  rate_limits:
  - actions:
    - request_headers:
        header_name: "x-header-name"
        descriptor_key: "header-name"
    hits_addend:
      format: "%REQ(x-test-hits-addend)%"
  - actions:
    - request_headers:
        header_name: "x-header-name"
        descriptor_key: "header-name"
    hits_addend:
      format: "%BYTES_RECEIVED%"
    apply_on_stream_done: true
    )EOF";
  setUpTest(filter_config_, route_config_yaml);

  request_headers_.addCopy("x-header-name", "header-value");
  request_headers_.addCopy("x-test-hits-addend", "1234");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
        EXPECT_EQ(1234, descriptors[0].hits_addend_.value());
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());

  filter_callbacks_.stream_info_.bytes_received_ = 789;

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
        EXPECT_EQ(789, descriptors[0].hits_addend_.value());
      });
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);
}

TEST_F(HttpRateLimitFilterTest, FailureModeZeroPercentFailsOpen) {

  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled(absl::string_view("test.ratelimit.failure_mode_deny_percent"),
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0))))
      .WillOnce(testing::Return(false));

  setUpTest(failure_mode_runtime_zero_percent_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, FailureModeHundredPercentFailsClose) {

  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled(absl::string_view("test.ratelimit.failure_mode_deny_percent"),
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100))))
      .WillOnce(testing::Return(true));

  setUpTest(failure_mode_runtime_hundred_percent_config_);
  InSequence s;

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));
  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce(WithArgs<0>([&](Filters::Common::RateLimit::RequestCallbacks& callbacks) -> void {
        request_callbacks_ = &callbacks;
      }));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));

  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&](const Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.getStatusValue(),
                  std::to_string(enumToInt(Http::Code::InternalServerError)));
      });

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, InlinedRateLimitAction) {
  setUpTest(inlined_rate_limit_actions_config_);
  request_headers_.addCopy("x-header-name", "header-value");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, PerRouteOverridesInlinedRateLimit) {
  const std::string route_config_yaml = R"EOF(
  domain: "foo"
  rate_limits:
  - actions:
    - request_headers:
        header_name: "x-header-name-route"
        descriptor_key: "header-name-route"
    )EOF";
  setUpTest(inlined_rate_limit_actions_config_, route_config_yaml);
  request_headers_.addCopy("x-header-name-route", "header-value");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("foo", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name-route", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "429"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());

  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
  EXPECT_EQ("request_rate_limited", filter_callbacks_.details());
}

TEST_F(HttpRateLimitFilterTest, InlinedRateLimitActionOnStreamDone) {
  setUpTest(inlined_rate_limit_actions_config_);
  request_headers_.addCopy("x-header-name", "header-value");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
        EXPECT_EQ("header-value", descriptors[0].entries_[0].value_);
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks,
                       const std::string& domain,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ("bar", domain);
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("generic_key", descriptors[0].entries_[0].key_);
        EXPECT_EQ("generic-key", descriptors[0].entries_[0].value_);
      });
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());

  EXPECT_EQ(
      0U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_4xx_).value());
  EXPECT_EQ(
      0U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

// A stream-done descriptor whose hits_addend is a %RESP()% substitution resolves the value from the
// response headers captured at encodeHeaders() time.
TEST_F(HttpRateLimitFilterTest, InlinedRateLimitActionOnStreamDoneResponseHeaderHitsAddend) {
  setUpTest(inlined_rate_limit_response_hits_addend_config_);
  request_headers_.addCopy("x-header-name", "header-value");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string&,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("header-name", descriptors[0].entries_[0].key_);
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  // The response carries the cost header that the stream-done descriptor reads via %RESP()%.
  response_headers_.addCopy("x-actual-cost", "7");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string&,
                       const std::vector<Envoy::RateLimit::Descriptor>& descriptors, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>, uint32_t) -> void {
        request_callbacks_ = &callbacks;
        EXPECT_EQ(1, descriptors.size());
        EXPECT_EQ("generic_key", descriptors[0].entries_[0].key_);
        EXPECT_EQ("generic-key", descriptors[0].entries_[0].value_);
        ASSERT_TRUE(descriptors[0].hits_addend_.has_value());
        EXPECT_EQ(7, descriptors[0].hits_addend_.value());
      });
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);
}

// When the response header referenced by %RESP()% is absent, the stream-done descriptor is dropped
// (the empty substitution is not a valid number), matching the pre-existing behavior for an
// unresolved hits_addend format.
TEST_F(HttpRateLimitFilterTest, InlinedRateLimitActionOnStreamDoneResponseHeaderMissing) {
  setUpTest(inlined_rate_limit_response_hits_addend_config_);
  request_headers_.addCopy("x-header-name", "header-value");

  EXPECT_CALL(*client_, limit(_, _, _, _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string&,
                       const std::vector<Envoy::RateLimit::Descriptor>&, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>,
                       uint32_t) -> void { request_callbacks_ = &callbacks; });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr,
                               std::make_unique<Http::TestResponseHeaderMapImpl>(), nullptr, "",
                               nullptr);

  // No x-actual-cost header on the response: the stream-done descriptor resolves to an empty
  // string, is not a valid number, and is dropped -- so no stream-done limit() call is made.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));

  EXPECT_CALL(*client_, limit(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*client_, detach()).Times(0);
  filter_->onDestroy();
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimitsMostSpecificOnly) {
  const std::string route_config_yaml = R"EOF(
  rate_limits_override_option: MOST_SPECIFIC_ONLY
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  )EOF";
  setUpTest(filter_config_, route_config_yaml);

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute vh_settings;
  TestUtility::loadFromYaml(R"EOF(
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "vh-key"
  )EOF",
                            vh_settings);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute vh_config(factory_context_, vh_settings, creation_status);
  EXPECT_OK(creation_status);
  EXPECT_CALL(filter_callbacks_, perFilterConfigs())
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&vh_config, route_config_.get()}));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "route-key"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimitsAllLevels) {
  const std::string vh_config_yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "vh-key"
  - actions:
    - generic_key:
        descriptor_value: "vh-done-key"
    apply_on_stream_done: true
  )EOF";
  const std::string route_config_yaml = R"EOF(
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  - actions:
    - generic_key:
        descriptor_value: "route-done-key"
    apply_on_stream_done: true
  )EOF";
  setUpTest(filter_config_, route_config_yaml);

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute vh_settings;
  TestUtility::loadFromYaml(vh_config_yaml, vh_settings);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute vh_config(factory_context_, vh_settings, creation_status);
  EXPECT_OK(creation_status);
  // A config without embedded rate limits contributes nothing.
  FilterConfigPerRoute empty_config(
      factory_context_, envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute(),
      creation_status);
  EXPECT_OK(creation_status);

  // Ascending order of specificity.
  EXPECT_CALL(filter_callbacks_, perFilterConfigs())
      .WillOnce(Return(
          Router::RouteSpecificFilterConfigs{&empty_config, &vh_config, route_config_.get()}));

  // Route level rate limits are ignored when the embedded rate limits are set.
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);

  // Descriptors from the more specific level come first.
  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "route-key"}}}, {{{"generic_key", "vh-key"}}}}),
                              _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string&,
                       const std::vector<Envoy::RateLimit::Descriptor>&, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>,
                       uint32_t) -> void { request_callbacks_ = &callbacks; });
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);

  // The stream done descriptors are merged from the same configs.
  EXPECT_CALL(*client_,
              limit(_, "foo",
                    testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                        {{{"generic_key", "route-done-key"}}}, {{{"generic_key", "vh-done-key"}}}}),
                    _, _, 0))
      .WillOnce([this](Filters::Common::RateLimit::RequestCallbacks& callbacks, const std::string&,
                       const std::vector<Envoy::RateLimit::Descriptor>&, Tracing::Span&,
                       OptRef<const StreamInfo::StreamInfo>,
                       uint32_t) -> void { request_callbacks_ = &callbacks; });
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimitsUnspecifiedFallsBackToMostSpecificOnly) {
  const std::string route_config_yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  )EOF";
  setUpTest(filter_config_, route_config_yaml);

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute vh_settings;
  TestUtility::loadFromYaml(R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "vh-key"
  )EOF",
                            vh_settings);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute vh_config(factory_context_, vh_settings, creation_status);
  EXPECT_OK(creation_status);
  EXPECT_CALL(filter_callbacks_, perFilterConfigs())
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&vh_config, route_config_.get()}));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "route-key"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, PerRouteRateLimitsAllLevelsInheritedAndFilterLevelIncluded) {
  const std::string filter_config_yaml = R"EOF(
  domain: foo
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "filter-key"
  )EOF";
  // No option at the most specific level.
  const std::string route_config_yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  )EOF";
  setUpTest(filter_config_yaml, route_config_yaml);

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute vh_settings;
  TestUtility::loadFromYaml(R"EOF(
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "vh-key"
  )EOF",
                            vh_settings);
  absl::Status creation_status = absl::OkStatus();
  FilterConfigPerRoute vh_config(factory_context_, vh_settings, creation_status);
  EXPECT_OK(creation_status);
  EXPECT_CALL(filter_callbacks_, perFilterConfigs())
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{&vh_config, route_config_.get()}));

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "route-key"}}},
                                  {{{"generic_key", "vh-key"}}},
                                  {{{"generic_key", "filter-key"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, FilterLevelAllLevelsOption) {
  const std::string filter_config_yaml = R"EOF(
  domain: foo
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "filter-key"
  )EOF";
  const std::string route_config_yaml = R"EOF(
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  )EOF";
  setUpTest(filter_config_yaml, route_config_yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo",
                    testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                        {{{"generic_key", "route-key"}}}, {{{"generic_key", "filter-key"}}}}),
                    _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, PerRouteOptionOverridesFilterLevelOption) {
  const std::string filter_config_yaml = R"EOF(
  domain: foo
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "filter-key"
  )EOF";
  const std::string route_config_yaml = R"EOF(
  rate_limits_override_option: MOST_SPECIFIC_ONLY
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "route-key"
  )EOF";
  setUpTest(filter_config_yaml, route_config_yaml);

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "route-key"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, AllLevelsWithoutPerRouteConfigs) {
  const std::string filter_config_yaml = R"EOF(
  domain: foo
  rate_limits_override_option: ALL_LEVELS
  rate_limits:
  - actions:
    - generic_key:
        descriptor_value: "filter-key"
  )EOF";
  setUpTest(filter_config_yaml);
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _)).Times(0);

  EXPECT_CALL(*client_, limit(_, "foo",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "filter-key"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

TEST_F(HttpRateLimitFilterTest, AllLevelsWithoutEmbeddedRateLimitsFallsBackToRoutePolicy) {
  const std::string filter_config_yaml = R"EOF(
  domain: foo
  rate_limits_override_option: ALL_LEVELS
  )EOF";
  setUpTest(filter_config_yaml, R"EOF(
  domain: bar
  )EOF");
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(SetArgReferee<0>(descriptor_));

  EXPECT_CALL(*client_, limit(_, "bar",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"descriptor_key", "descriptor_value"}}}}),
                              _, _, 0));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
}

struct RecordedConsumerCall {
  Envoy::RateLimit::OverallStatus overall_status;
  std::vector<Envoy::RateLimit::Descriptor> descriptors;
  std::vector<Envoy::RateLimit::DescriptorStatus> statuses;
  std::string observed_req_header;
  bool had_backend_metadata{false};
};

class ConfigurableResponseConsumer : public Envoy::RateLimit::ResponseConsumer {
public:
  ConfigurableResponseConsumer(std::shared_ptr<std::vector<RecordedConsumerCall>> calls,
                               Envoy::RateLimit::ResponseConsumerResult result)
      : calls_(std::move(calls)), result_(result) {}

  Envoy::RateLimit::ResponseConsumerResult
  consume(Envoy::RateLimit::OverallStatus overall_status,
          absl::Span<const Envoy::RateLimit::Descriptor> descriptors,
          absl::Span<const Envoy::RateLimit::DescriptorStatus> statuses,
          Http::RequestHeaderMap& request_headers,
          StreamInfo::StreamInfo& stream_info) const override {
    RecordedConsumerCall call;
    call.overall_status = overall_status;
    call.descriptors.assign(descriptors.begin(), descriptors.end());
    call.statuses.assign(statuses.begin(), statuses.end());
    const auto hdr = request_headers.get(Http::LowerCaseString("x-rls-req-header"));
    if (!hdr.empty()) {
      call.observed_req_header = std::string(hdr[0]->value().getStringView());
    }
    const auto& filter_md = stream_info.dynamicMetadata().filter_metadata();
    call.had_backend_metadata = filter_md.contains("envoy.filters.http.ratelimit");
    calls_->push_back(std::move(call));
    return result_;
  }

private:
  std::shared_ptr<std::vector<RecordedConsumerCall>> calls_;
  const Envoy::RateLimit::ResponseConsumerResult result_;
};

class ConfigurableResponseConsumerFactory : public Envoy::RateLimit::ResponseConsumerFactory {
public:
  ConfigurableResponseConsumerFactory(std::string name,
                                      std::shared_ptr<std::vector<RecordedConsumerCall>> calls,
                                      Envoy::RateLimit::ResponseConsumerResult result,
                                      absl::Status create_status = absl::OkStatus())
      : name_(std::move(name)), calls_(std::move(calls)), result_(result),
        create_status_(std::move(create_status)) {}

  std::string name() const override { return name_; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  absl::StatusOr<Envoy::RateLimit::ResponseConsumerPtr>
  createResponseConsumerFromProto(const Protobuf::Message&,
                                  Server::Configuration::CommonFactoryContext&) override {
    if (!create_status_.ok()) {
      return create_status_;
    }
    return std::make_unique<ConfigurableResponseConsumer>(calls_, result_);
  }

private:
  const std::string name_;
  std::shared_ptr<std::vector<RecordedConsumerCall>> calls_;
  const Envoy::RateLimit::ResponseConsumerResult result_;
  const absl::Status create_status_;
};

TEST_F(HttpRateLimitFilterTest, ResponseConsumerConfigValidation) {
  // 1) response_consumer without request_quota_mode: CHECK is rejected.
  {
    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
domain: foo
response_consumer:
  name: test.validation_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(status.message(), testing::HasSubstr("CHECK"));
  }

  // 2) response_consumer with request_quota_mode: CHECK_AND_CONSUME is rejected.
  {
    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
domain: foo
request_quota_mode: CHECK_AND_CONSUME
response_consumer:
  name: test.validation_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  }

  // 3) Unregistered response_consumer factory is rejected.
  {
    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.nonexistent_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(status.message(), testing::HasSubstr("test.nonexistent_consumer"));
    EXPECT_THAT(status.message(), testing::HasSubstr("google.protobuf.Struct"));
  }

  // 4) Registered response_consumer with request_quota_mode: CHECK succeeds.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.validation_consumer", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Default,
                                                 false});
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.validation_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_TRUE(status.ok());
    EXPECT_NE(config.responseConsumer(), nullptr);
  }

  // 5) Factory returning an error status propagates it to creation_status.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.failing_consumer", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Default,
                                                 false},
        absl::InvalidArgumentError("bad consumer config"));
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.failing_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(status.message(), testing::HasSubstr("bad consumer config"));
  }

  // 6) Malformed typed_config sets creation_status instead of throwing.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.malformed_consumer", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Default,
                                                 false});
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config;
    proto_config.set_domain("foo");
    proto_config.set_request_quota_mode(
        envoy::extensions::filters::http::ratelimit::v3::RateLimit::CHECK);
    proto_config.mutable_response_consumer()->set_name("test.malformed_consumer");
    proto_config.mutable_response_consumer()->mutable_typed_config()->set_type_url(
        "type.googleapis.com/google.protobuf.Struct");
    // Invalid protobuf wire bytes for Struct.
    proto_config.mutable_response_consumer()->mutable_typed_config()->set_value("\xff\xff\xff\xff");
    absl::Status status = absl::OkStatus();
    FilterConfig config(proto_config, factory_context_.local_info_,
                        *factory_context_.store_.rootScope(), factory_context_.runtime_loader_,
                        factory_context_, status);
    EXPECT_FALSE(status.ok());
  }
}

TEST_F(HttpRateLimitFilterTest, RequestAndStreamDoneQuotaModes) {
  using QuotaMode = envoy::service::ratelimit::v3::QuotaMode;

  // CHECK on request path and CONSUME on stream completion.
  {
    const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
stream_done_quota_mode: CONSUME
rate_limits:
- actions:
  - generic_key:
      descriptor_value: req-key
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_value: done-key
)EOF";
    setUpTest(yaml);

    EXPECT_CALL(*client_, limit(_, "foo",
                                testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                    {{{"generic_key", "req-key"}}}}),
                                _, _, 0, QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));

    EXPECT_CALL(filter_callbacks_, continueDecoding());
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                                 nullptr, "", nullptr);

    EXPECT_CALL(*client_, limit(_, "foo",
                                testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                    {{{"generic_key", "done-key"}}}}),
                                _, _, 0, QuotaMode::CONSUME))
        .WillOnce(WithArgs<0>([](Filters::Common::RateLimit::RequestCallbacks& cb) {
          cb.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr, "",
                      nullptr);
        }));
    EXPECT_CALL(*client_, detach());
    filter_->onDestroy();
  }

  // CHECK_AND_CONSUME on request path.
  {
    const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK_AND_CONSUME
rate_limits:
- actions:
  - generic_key:
      descriptor_value: req-key
)EOF";
    setUpTest(yaml);

    EXPECT_CALL(*client_, limit(_, "foo", _, _, _, 0, QuotaMode::CHECK_AND_CONSUME));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));
  }
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerAllowOverridesOverLimitAndSuppressesHeaders) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.allow_consumer", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
enable_x_ratelimit_headers: DRAFT_VERSION_03
enable_retry_after_header: true
response_consumer:
  name: test.allow_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_key: ai_target
      descriptor_value: primary
- actions:
  - generic_key:
      descriptor_key: ai_target
      descriptor_value: fallback
)EOF";
  setUpTest(yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  auto statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(2);
  (*statuses)[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  (*statuses)[0].mutable_current_limit()->set_requests_per_unit(60);
  (*statuses)[0].mutable_current_limit()->set_unit(
      envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE);
  (*statuses)[0].mutable_current_limit()->mutable_unit_multiplier()->set_value(2);
  (*statuses)[0].set_limit_remaining(0);
  (*statuses)[0].mutable_duration_until_reset()->set_seconds(30);
  (*statuses)[1].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  (*statuses)[1].mutable_current_limit()->set_requests_per_unit(100);
  (*statuses)[1].mutable_current_limit()->set_unit(
      envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR);
  (*statuses)[1].set_limit_remaining(80);
  (*statuses)[1].mutable_duration_until_reset()->set_seconds(120);

  auto backend_resp_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{"x-rls-overlimit", "1"}});
  auto backend_req_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      Http::TestRequestHeaderMapImpl{{"x-rls-req-header", "from-rls"}});
  auto backend_md = std::make_unique<Protobuf::Struct>();
  (*backend_md->mutable_fields())["k"].set_string_value("v");

  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, _)).Times(0);

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                               std::move(statuses), std::move(backend_resp_headers),
                               std::move(backend_req_headers), "over limit", std::move(backend_md));

  // Verify consumer saw backend metadata, backend request headers, and converted
  // DescriptorStatuses.
  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ((*calls)[0].overall_status, Envoy::RateLimit::OverallStatus::OverLimit);
  EXPECT_EQ((*calls)[0].observed_req_header, "from-rls");
  EXPECT_TRUE((*calls)[0].had_backend_metadata);
  ASSERT_EQ((*calls)[0].statuses.size(), 2);
  EXPECT_EQ((*calls)[0].statuses[0].code, Envoy::RateLimit::DescriptorStatus::Code::OverLimit);
  ASSERT_TRUE((*calls)[0].statuses[0].current_limit.has_value());
  EXPECT_EQ((*calls)[0].statuses[0].current_limit->requests_per_unit_, 60U);
  EXPECT_EQ((*calls)[0].statuses[0].current_limit->unit_, envoy::type::v3::RateLimitUnit::MINUTE);
  EXPECT_EQ((*calls)[0].statuses[0].current_limit->unit_multiplier_, 2U);
  EXPECT_EQ((*calls)[0].statuses[0].limit_remaining, 0U);
  EXPECT_EQ((*calls)[0].statuses[0].duration_until_reset, std::chrono::milliseconds(30000));
  EXPECT_EQ((*calls)[0].statuses[1].code, Envoy::RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ((*calls)[0].statuses[1].current_limit->unit_, envoy::type::v3::RateLimitUnit::HOUR);
  EXPECT_EQ((*calls)[0].statuses[1].limit_remaining, 80U);

  // Verify stats: ok + over_limit_overridden incremented, no over_limit or 429 HTTP code stats.
  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString("ratelimit.over_limit_overridden")
                    .value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      0U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());

  // Verify response headers contain no x-envoy-ratelimited, X-RateLimit-*, or RLS over-limit
  // headers.
  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
  EXPECT_EQ("", resp_headers.get_("x-envoy-ratelimited"));
  EXPECT_EQ("", resp_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ("", resp_headers.get_("x-rls-overlimit"));
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerRejectForces429AndSkipsClearRouteCache) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.reject_consumer", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
enable_x_ratelimit_headers: DRAFT_VERSION_03
enable_retry_after_header: true
response_consumer:
  name: test.reject_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF";
  setUpTest(yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  auto statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(1);
  (*statuses)[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  (*statuses)[0].set_shadow_over_limit(true);
  (*statuses)[0].mutable_current_limit()->set_requests_per_unit(100);
  (*statuses)[0].mutable_current_limit()->set_unit(
      envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE);
  (*statuses)[0].set_limit_remaining(10);
  (*statuses)[0].mutable_duration_until_reset()->set_seconds(30);

  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
  // No generated or backend-supplied X-RateLimit-* or Retry-After headers are emitted on
  // OK -> Reject, while unrelated backend response headers are preserved.
  auto backend_resp_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{"x-ratelimit-limit", "100"},
                                      {"x-ratelimit-remaining", "10"},
                                      {"x-ratelimit-reset", "30"},
                                      {"retry-after", "30"},
                                      {"x-rls-custom", "keep"}});
  Http::TestResponseHeaderMapImpl expected_headers{
      {":status", "429"},
      {"x-rls-custom", "keep"},
      {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, std::move(statuses),
                               std::move(backend_resp_headers), nullptr, "", nullptr);

  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ((*calls)[0].overall_status, Envoy::RateLimit::OverallStatus::Ok);
  ASSERT_EQ((*calls)[0].statuses.size(), 1);
  EXPECT_TRUE((*calls)[0].statuses[0].shadow_over_limit);
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(upstream_rq_429_).value());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerNotInvokedWhenNotEnforced) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.not_enforced_consumer", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 50
    denominator: HUNDRED
response_consumer:
  name: test.not_enforced_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF";
  // Verify filter_enforced is rolled exactly once per request.
  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled("test_enforced", testing::A<const envoy::type::v3::FractionalPercent&>()))
      .Times(1)
      .WillOnce(Return(false));
  setUpTest(yaml);

  // OverLimit when filter_enforced is false: consumer is NOT invoked, no 429, no clearRouteCache,
  // over_limit=1, over_limit_overridden=0, and x-envoy-ratelimited is added to eventual response.
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr, nullptr,
                               nullptr, "", nullptr);
  EXPECT_TRUE(calls->empty());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString("ratelimit.over_limit_overridden")
                    .value());
  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
  EXPECT_EQ("true", resp_headers.get_("x-envoy-ratelimited"));
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerFilterEnforcedSingleRollWhenTrue) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.enforced_single_roll", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Default,
                                               /*clear_route_cache=*/false});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
filter_enforced:
  runtime_key: test_enforced_true
  default_value:
    numerator: 50
    denominator: HUNDRED
response_consumer:
  name: test.enforced_single_roll
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF";
  // Must roll filter_enforced once across consumer gating and 429 enforcement.
  EXPECT_CALL(
      factory_context_.runtime_loader_.snapshot_,
      featureEnabled("test_enforced_true", testing::A<const envoy::type::v3::FractionalPercent&>()))
      .Times(1)
      .WillOnce(Return(true));
  setUpTest(yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true));
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr, nullptr,
                               nullptr, "", nullptr);
  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString("ratelimit.over_limit_overridden")
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerErrorAllowFailClosedStillErrors) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.err_allow_deny", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
failure_mode_deny: true
response_consumer:
  name: test.err_allow_deny
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  // Consumer Allow is ignored on Error: failure_mode_deny: true sends 500, error=1, ok=0.
  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));
  Http::TestResponseHeaderMapImpl expected_500{{":status", "500"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_500), true));
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);
  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ((*calls)[0].overall_status, Envoy::RateLimit::OverallStatus::Error);
  EXPECT_TRUE((*calls)[0].statuses.empty());
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(
      0U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerErrorRejectFailOpenStillFailsOpen) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.err_reject_allow", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
failure_mode_deny: false
response_consumer:
  name: test.err_reject_allow
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  // Consumer Reject is ignored on Error: failure_mode_deny: false fails open, error=1,
  // failure_mode_allowed=1, over_limit=0, and honors clear_route_cache.
  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited))
      .Times(0);
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);
  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ((*calls)[0].overall_status, Envoy::RateLimit::OverallStatus::Error);
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_failure_mode_allowed_)
                    .value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerErrorRejectFailClosedUsesStatusOnError) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.err_reject_deny", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                               /*clear_route_cache=*/false});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
failure_mode_deny: true
status_on_error:
  code: ServiceUnavailable
response_consumer:
  name: test.err_reject_deny
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  // Uses status_on_error (503) and RateLimitServiceError, NOT 429 or x-envoy-ratelimited.
  EXPECT_CALL(filter_callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));
  Http::TestResponseHeaderMapImpl expected_503{{":status", "503"}};
  EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_503), true));
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                               nullptr, "", nullptr);
  EXPECT_EQ(
      1U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromStatName(ratelimit_over_limit_)
                    .value());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerOverLimitReject) {
  // OverLimit + Reject keeps 429 and populates Retry-After.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.ol_reject", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                                 /*clear_route_cache=*/false});
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
enable_retry_after_header: true
response_consumer:
  name: test.ol_reject
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));

    auto statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(1);
    (*statuses)[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
    (*statuses)[0].mutable_duration_until_reset()->set_seconds(45);

    EXPECT_CALL(filter_callbacks_.stream_info_,
                setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
    Http::TestResponseHeaderMapImpl expected_429{
        {":status", "429"},
        {"x-envoy-ratelimited", Http::Headers::get().EnvoyRateLimitedValues.True},
        {"retry-after", "45"}};
    EXPECT_CALL(filter_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_429), true));
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit,
                                 std::move(statuses), nullptr, nullptr, "", nullptr);
    EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                      ->statsScope()
                      .counterFromStatName(ratelimit_over_limit_)
                      .value());
  }
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerOkAllowPreservesXRateLimitHeaders) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.ok_allow", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                               /*clear_route_cache=*/false});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
enable_x_ratelimit_headers: DRAFT_VERSION_03
response_consumer:
  name: test.ok_allow
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  auto statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(1);
  (*statuses)[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  (*statuses)[0].mutable_current_limit()->set_requests_per_unit(100);
  (*statuses)[0].mutable_current_limit()->set_unit(
      envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::SECOND);
  (*statuses)[0].set_limit_remaining(99);
  (*statuses)[0].mutable_duration_until_reset()->set_seconds(1);

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, std::move(statuses),
                               nullptr, nullptr, "", nullptr);
  EXPECT_EQ(
      1U, filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
  EXPECT_EQ(0U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString("ratelimit.over_limit_overridden")
                    .value());
  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
  EXPECT_EQ("99", resp_headers.get_("x-ratelimit-remaining"));
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerSyncAllowAndSyncReject) {
  // Synchronous OverLimit + Allow + clear_route_cache -> Continue.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.sync_allow", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                                 /*clear_route_cache=*/true});
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.sync_allow
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
    EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache());
    EXPECT_CALL(filter_callbacks_, continueDecoding()).Times(0);
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([](Filters::Common::RateLimit::RequestCallbacks& cb) {
          cb.complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr, nullptr, nullptr,
                      "", nullptr);
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
    EXPECT_EQ(
        1U,
        filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_ok_).value());
    EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                      ->statsScope()
                      .counterFromString("ratelimit.over_limit_overridden")
                      .value());
  }

  // Synchronous OK + Reject -> StopIteration with 429.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory factory(
        "test.sync_reject", calls,
        Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Reject,
                                                 /*clear_route_cache=*/true});
    Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

    setUpTest(R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.sync_reject
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF");
    EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(filter_callbacks_.stream_info_,
                setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
    EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true));
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([](Filters::Common::RateLimit::RequestCallbacks& cb) {
          cb.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr, "",
                      nullptr);
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));
  }
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerDescriptorStatusConversionAndLengthMismatch) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.convert_consumer", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Default, false});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
response_consumer:
  name: test.convert_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: d0
- actions:
  - generic_key:
      descriptor_value: d1
- actions:
  - generic_key:
      descriptor_value: d2
- actions:
  - generic_key:
      descriptor_value: d3
- actions:
  - generic_key:
      descriptor_value: d4
- actions:
  - generic_key:
      descriptor_value: d5
- actions:
  - generic_key:
      descriptor_value: d6
- actions:
  - generic_key:
      descriptor_value: d7
)EOF";
  setUpTest(yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  using RLUnit = envoy::service::ratelimit::v3::RateLimitResponse::RateLimit;
  const RLUnit::Unit units[8] = {RLUnit::SECOND, RLUnit::MINUTE, RLUnit::HOUR, RLUnit::DAY,
                                 RLUnit::WEEK,   RLUnit::MONTH,  RLUnit::YEAR, RLUnit::UNKNOWN};
  const envoy::type::v3::RateLimitUnit expected_units[8] = {
      envoy::type::v3::RateLimitUnit::SECOND, envoy::type::v3::RateLimitUnit::MINUTE,
      envoy::type::v3::RateLimitUnit::HOUR,   envoy::type::v3::RateLimitUnit::DAY,
      envoy::type::v3::RateLimitUnit::WEEK,   envoy::type::v3::RateLimitUnit::MONTH,
      envoy::type::v3::RateLimitUnit::YEAR,   envoy::type::v3::RateLimitUnit::UNKNOWN};

  auto statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(8);
  for (int i = 0; i < 8; ++i) {
    (*statuses)[i].set_code(i == 0 ? envoy::service::ratelimit::v3::RateLimitResponse::UNKNOWN
                                   : envoy::service::ratelimit::v3::RateLimitResponse::OK);
    (*statuses)[i].mutable_current_limit()->set_requests_per_unit(10 + i);
    (*statuses)[i].mutable_current_limit()->set_unit(units[i]);
    if (i == 0) {
      // Zero unit_multiplier from unvalidated RLS response is clamped to 1.
      (*statuses)[i].mutable_current_limit()->mutable_unit_multiplier()->set_value(0);
      // Negative duration_until_reset maps to std::nullopt.
      (*statuses)[i].mutable_duration_until_reset()->set_seconds(-5);
    } else if (i == 1) {
      // Out-of-range duration maps to std::nullopt.
      (*statuses)[i].mutable_duration_until_reset()->set_seconds(
          std::numeric_limits<int64_t>::max());
    }
    (*statuses)[i].set_limit_remaining(i);
  }

  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, std::move(statuses),
                               nullptr, nullptr, "", nullptr);

  ASSERT_EQ(calls->size(), 1);
  ASSERT_EQ((*calls)[0].statuses.size(), 8);
  EXPECT_EQ((*calls)[0].statuses[0].code, Envoy::RateLimit::DescriptorStatus::Code::Unknown);
  EXPECT_EQ((*calls)[0].statuses[0].current_limit->unit_multiplier_, 1U);
  EXPECT_FALSE((*calls)[0].statuses[0].duration_until_reset.has_value());
  EXPECT_EQ((*calls)[0].statuses[1].current_limit->unit_multiplier_, 1U);
  EXPECT_FALSE((*calls)[0].statuses[1].duration_until_reset.has_value());
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE((*calls)[0].statuses[i].current_limit.has_value());
    EXPECT_EQ((*calls)[0].statuses[i].current_limit->unit_, expected_units[i]);
  }

  // Length mismatch: statuses.size() != descriptors_.size() passes empty statuses span.
  calls->clear();
  setUpTest(yaml);
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  auto short_statuses = std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(1);
  (*short_statuses)[0].set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK,
                               std::move(short_statuses), nullptr, nullptr, "", nullptr);
  ASSERT_EQ(calls->size(), 1);
  EXPECT_TRUE((*calls)[0].statuses.empty());

  // Empty statuses list (non-null, size 0) also passes empty statuses span without warning.
  calls->clear();
  setUpTest(yaml);
  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK,
                               std::make_unique<Filters::Common::RateLimit::DescriptorStatusList>(),
                               nullptr, nullptr, "", nullptr);
  ASSERT_EQ(calls->size(), 1);
  EXPECT_TRUE((*calls)[0].statuses.empty());
}

TEST_F(HttpRateLimitFilterTest, ResponseConsumerNullDownstreamCallbacks) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.null_downstream_cb", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
failure_mode_deny: false
response_consumer:
  name: test.null_downstream_cb
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
rate_limits:
- actions:
  - generic_key:
      descriptor_value: k
)EOF";

  // 1) OK path with nullopt downstreamCallbacks does not crash.
  {
    setUpTest(yaml);
    ON_CALL(filter_callbacks_, downstreamCallbacks())
        .WillByDefault(Return(OptRef<Http::DownstreamStreamFilterCallbacks>{}));
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));
    EXPECT_CALL(filter_callbacks_, continueDecoding());
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                                 nullptr, "", nullptr);
  }

  // 2) Fail-open Error path with nullopt downstreamCallbacks does not crash.
  {
    setUpTest(yaml);
    ON_CALL(filter_callbacks_, downstreamCallbacks())
        .WillByDefault(Return(OptRef<Http::DownstreamStreamFilterCallbacks>{}));
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));
    EXPECT_CALL(filter_callbacks_, continueDecoding());
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                                 nullptr, "", nullptr);
  }
}

TEST_F(HttpRateLimitFilterTest, StreamDoneConsumeSkippedOnLocal429And500) {
  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
stream_done_quota_mode: CONSUME
failure_mode_deny: true
rate_limits:
- actions:
  - generic_key:
      descriptor_value: req-key
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_value: done-key
)EOF";

  // 1) OverLimit local 429 skips CONSUME in onDestroy.
  {
    setUpTest(yaml);
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));

    EXPECT_CALL(filter_callbacks_.stream_info_,
                setResponseFlag(StreamInfo::CoreResponseFlag::RateLimited));
    EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true));
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr,
                                 nullptr, nullptr, "", nullptr);

    EXPECT_CALL(*client_, limit(_, _, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*client_, detach()).Times(0);
    filter_->onDestroy();
  }

  // 2) Fail-closed Error 500 skips CONSUME in onDestroy.
  {
    setUpTest(yaml);
    EXPECT_CALL(*client_,
                limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
        .WillOnce(WithArgs<0>([this](Filters::Common::RateLimit::RequestCallbacks& cb) {
          request_callbacks_ = &cb;
        }));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers_, false));

    EXPECT_CALL(filter_callbacks_.stream_info_,
                setResponseFlag(StreamInfo::CoreResponseFlag::RateLimitServiceError));
    EXPECT_CALL(filter_callbacks_, encodeHeaders_(_, true));
    request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr,
                                 nullptr, "", nullptr);

    EXPECT_CALL(*client_, limit(_, _, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*client_, detach()).Times(0);
    filter_->onDestroy();
  }
}

TEST_F(HttpRateLimitFilterTest, StreamDoneErrorIncrementsStreamDoneErrorCounter) {
  const std::string yaml = R"EOF(
domain: foo
request_quota_mode: CHECK
stream_done_quota_mode: CONSUME
rate_limits:
- actions:
  - generic_key:
      descriptor_value: req-key
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_value: done-key
)EOF";
  setUpTest(yaml);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr,
                               nullptr, "", nullptr);

  EXPECT_CALL(*client_,
              limit(_, "foo", _, _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CONSUME))
      .WillOnce(WithArgs<0>([](Filters::Common::RateLimit::RequestCallbacks& cb) {
        cb.complete(Filters::Common::RateLimit::LimitStatus::Error, nullptr, nullptr, nullptr, "",
                    nullptr);
      }));
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();

  EXPECT_EQ(1U, filter_callbacks_.clusterInfo()
                    ->statsScope()
                    .counterFromString("ratelimit.stream_done_error")
                    .value());
  EXPECT_EQ(
      0U,
      filter_callbacks_.clusterInfo()->statsScope().counterFromStatName(ratelimit_error_).value());
}

TEST_F(HttpRateLimitFilterTest, StreamDoneConsumeRefreshesRouteAfterClearRouteCache) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory factory(
      "test.reroute_consumer", calls,
      Envoy::RateLimit::ResponseConsumerResult{Envoy::RateLimit::ResponseDecision::Allow,
                                               /*clear_route_cache=*/true});
  Registry::InjectFactory<Envoy::RateLimit::ResponseConsumerFactory> reg(factory);

  setUpTest(R"EOF(
domain: filter-domain
request_quota_mode: CHECK
stream_done_quota_mode: CONSUME
response_consumer:
  name: test.reroute_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF");

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute old_proto;
  TestUtility::loadFromYaml(R"EOF(
domain: old-domain
rate_limits:
- actions:
  - generic_key:
      descriptor_value: old-req
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_value: old-done
)EOF",
                            old_proto);
  absl::Status status = absl::OkStatus();
  FilterConfigPerRoute old_per_route(factory_context_, old_proto, status);
  ASSERT_TRUE(status.ok());

  envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute new_proto;
  TestUtility::loadFromYaml(R"EOF(
domain: new-domain
rate_limits:
- actions:
  - generic_key:
      descriptor_value: new-req
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_value: new-done
)EOF",
                            new_proto);
  FilterConfigPerRoute new_per_route(factory_context_, new_proto, status);
  ASSERT_TRUE(status.ok());

  const Router::RouteSpecificFilterConfig* active_per_route = &old_per_route;
  ON_CALL(filter_callbacks_, perFilterConfigs())
      .WillByDefault(testing::Invoke(
          [&]() -> Router::RouteSpecificFilterConfigs { return {active_per_route}; }));

  EXPECT_CALL(*client_, limit(_, "old-domain",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "old-req"}}}}),
                              _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CHECK))
      .WillOnce(WithArgs<0>(
          [this](Filters::Common::RateLimit::RequestCallbacks& cb) { request_callbacks_ = &cb; }));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));

  // Consumer returns Allow + clear_route_cache; simulate router picking the new route.
  EXPECT_CALL(filter_callbacks_.downstream_callbacks_, clearRouteCache())
      .WillOnce(testing::Invoke([&]() { active_per_route = &new_per_route; }));
  EXPECT_CALL(filter_callbacks_, continueDecoding());
  request_callbacks_->complete(Filters::Common::RateLimit::LimitStatus::OverLimit, nullptr, nullptr,
                               nullptr, "", nullptr);

  // onDestroy refreshes route context and sends CONSUME to new-domain with new-done.
  EXPECT_CALL(*client_, limit(_, "new-domain",
                              testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                  {{{"generic_key", "new-done"}}}}),
                              _, _, 0, envoy::service::ratelimit::v3::QuotaMode::CONSUME))
      .WillOnce(WithArgs<0>([](Filters::Common::RateLimit::RequestCallbacks& cb) {
        cb.complete(Filters::Common::RateLimit::LimitStatus::OK, nullptr, nullptr, nullptr, "",
                    nullptr);
      }));
  EXPECT_CALL(*client_, detach());
  filter_->onDestroy();
}

} // namespace
} // namespace RateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
