#include "envoy/extensions/filters/http/local_ratelimit/v3/local_rate_limit.pb.h"

#include "source/common/singleton/manager_impl.h"
#include "source/extensions/filters/http/local_ratelimit/local_ratelimit.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/thread_factory_for_test.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Return;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace LocalRateLimitFilter {

static constexpr absl::string_view config_yaml = R"(
stat_prefix: test
rate_limited_as_resource_exhausted: {}
token_bucket:
  max_tokens: {}
  tokens_per_fill: 1
  fill_interval: 1000s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_headers_to_add:
  - append_action: OVERWRITE_IF_EXISTS_OR_ADD
    header:
      key: x-test-rate-limit
      value: 'true'
  - header:
      key: test-resp-req-id
      value: '%REQ(test-req-id)%'
request_headers_to_add_when_not_enforced:
  - append_action: OVERWRITE_IF_EXISTS_OR_ADD
    header:
      key: x-local-ratelimited
      value: 'true'
local_rate_limit_per_downstream_connection: {}
enable_x_ratelimit_headers: {}
enable_retry_after_header: {}
status:
  code: {}
  )";
// '{}' used in the yaml config above are position dependent placeholders used for substitutions.
// Different test cases toggle functionality based on these positional placeholder variables
// For instance, fmt::format(config_yaml, "1", "false") substitutes '1' and 'false' for 'max_tokens'
// and 'local_rate_limit_per_downstream_connection' configurations, respectively.

static constexpr absl::string_view simple_config_yaml_without_enforce = R"(
  stat_prefix: test
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 1000s
  filter_enabled:
    runtime_key: test_enabled
    default_value:
      numerator: 100
      denominator: HUNDRED
)";

static constexpr absl::string_view custom_retry_after_config_yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: 1
  tokens_per_fill: 1
  fill_interval: 1000s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_headers_to_add:
  - header:
      key: retry-after
      value: '120'
enable_retry_after_header: true
)";

class FilterTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  FilterTest() = default;

  void setup(const std::string& yaml, const bool enabled = true, const bool enforced = true,
             const bool has_enabled = true, const bool has_enforced = true) {
    if (has_enabled) {
      EXPECT_CALL(
          factory_context_.runtime_loader_.snapshot_,
          featureEnabled(absl::string_view("test_enabled"),
                         testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100))))
          .WillRepeatedly(testing::Return(enabled));
    } else {
      ASSERT(!enabled); // No filter_enabled and this should be false always.
    }

    if (has_enforced) {
      EXPECT_CALL(
          factory_context_.runtime_loader_.snapshot_,
          featureEnabled(absl::string_view("test_enforced"),
                         testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100))))
          .WillRepeatedly(testing::Return(enforced));
    } else {
      ASSERT(!enforced); // No filter_enforced and this should be false always.
    }

    ON_CALL(decoder_callbacks_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));
    ON_CALL(decoder_callbacks_2_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));

    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit config;
    TestUtility::loadFromYaml(yaml, config);
    absl::Status creation_status = absl::OkStatus();
    config_ = std::make_shared<FilterConfig>(config, factory_context_, *stats_.rootScope(),
                                             creation_status);
    ASSERT_TRUE(creation_status.ok()) << creation_status.message();
    filter_ = std::make_shared<Filter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);

    filter_2_ = std::make_shared<Filter>(config_);
    filter_2_->setDecoderFilterCallbacks(decoder_callbacks_2_);
  }

  void expectRemaining(uint64_t remaining) {
    ASSERT_NE(nullptr, filter_->token_bucket_context_);
    EXPECT_EQ(remaining, filter_->token_bucket_context_->remainingTokens());
  }

  void expectRemainingAfterRequest(absl::Span<const RateLimit::Descriptor> descriptors,
                                   uint64_t remaining) {
    const auto result = filter_->evaluateDescriptors(descriptors);
    EXPECT_TRUE(result.allowed);
    ASSERT_NE(nullptr, result.token_bucket_context);
    EXPECT_EQ(remaining, result.token_bucket_context->remainingTokens());
  }

  // onDestroy() reads the headers from the stream, which owns them.
  void setStreamHeaders(Http::RequestHeaderMap* request_headers,
                        Http::ResponseHeaderMap* response_headers = nullptr) {
    ON_CALL(decoder_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRefFromPtr(request_headers)));
    ON_CALL(decoder_callbacks_, responseHeaders())
        .WillByDefault(Return(makeOptRefFromPtr(response_headers)));
  }

  uint64_t findCounter(const std::string& name) {
    const auto counter = TestUtility::findCounter(stats_, name);
    return counter != nullptr ? counter->value() : 0;
  }

  Http::Code toErrorCode(const uint64_t code) { return config_->toErrorCode(code); }

  Stats::IsolatedStoreImpl stats_;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_2_;
  NiceMock<Event::MockDispatcher> dispatcher_;

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;

  std::shared_ptr<FilterConfig> config_;
  std::shared_ptr<Filter> filter_;
  std::shared_ptr<Filter> filter_2_;
};

TEST_F(FilterTest, Runtime) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"), false, false);
  EXPECT_EQ(&factory_context_.runtime_loader_, &(config_->runtime()));
}

TEST_F(FilterTest, ToErrorCode) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"), false, false);
  EXPECT_EQ(Http::Code::BadRequest, toErrorCode(400));
}

TEST_F(FilterTest, Disabled) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"), false, false);
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
}

TEST_F(FilterTest, NoEnforced) {
  setup(std::string(simple_config_yaml_without_enforce), true, false, true, false);
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
}

TEST_F(FilterTest, RequestOk) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_2_->decodeHeaders(headers, false));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestOkPerConnection) {
  setup(fmt::format(config_yaml, "false", "1", "true", "\"OFF\"", "false", "429"));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(headers, false));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestRateLimited) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                   absl::string_view details) {
        EXPECT_EQ(Http::Code::TooManyRequests, code);
        EXPECT_EQ("local_rate_limited", body);

        Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
        modify_headers(response_headers);
        EXPECT_EQ("true", response_headers.get(Http::LowerCaseString("x-test-rate-limit"))[0]
                              ->value()
                              .getStringView());
        // Make sure that generated local reply headers contain a value dynamically
        // generated by header formatter REQ(test-req-id)
        EXPECT_EQ("123", response_headers.get(Http::LowerCaseString("test-resp-req-id"))[0]
                             ->value()
                             .getStringView());
        EXPECT_EQ(grpc_status, std::nullopt);
        EXPECT_EQ(details, "local_rate_limited");
      });

  // Add a custom header to the request.
  // Locally generated reply is configured to refer to this value.
  Http::TestRequestHeaderMapImpl request_headers{{"test-req-id", "123"}};
  NiceMock<StreamInfo::MockStreamInfo> stream_info;

  EXPECT_CALL(decoder_callbacks_2_, streamInfo).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, getRequestHeaders).WillRepeatedly(Return(&request_headers));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestRateLimitedResourceExhausted) {
  setup(fmt::format(config_yaml, "true", "1", "false", "\"OFF\"", "false", "429"));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                   absl::string_view details) {
        EXPECT_EQ(Http::Code::TooManyRequests, code);
        EXPECT_EQ("local_rate_limited", body);

        Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
        modify_headers(response_headers);
        EXPECT_EQ("true", response_headers.get(Http::LowerCaseString("x-test-rate-limit"))[0]
                              ->value()
                              .getStringView());
        // Make sure that generated local reply headers contain a value dynamically
        // generated by header formatter REQ(test-req-id)
        EXPECT_EQ("123", response_headers.get(Http::LowerCaseString("test-resp-req-id"))[0]
                             ->value()
                             .getStringView());
        EXPECT_EQ(grpc_status,
                  std::make_optional(Grpc::Status::WellKnownGrpcStatus::ResourceExhausted));
        EXPECT_EQ(details, "local_rate_limited");
      });

  // Add a custom header to the request.
  // Locally generated reply is configured to refer to this value.
  Http::TestRequestHeaderMapImpl request_headers{{"test-req-id", "123"}};
  NiceMock<StreamInfo::MockStreamInfo> stream_info;

  EXPECT_CALL(decoder_callbacks_2_, streamInfo).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, getRequestHeaders).WillRepeatedly(Return(&request_headers));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

/*
This test sets 'local_rate_limit_per_downstream_connection' to true. Doing this enables per
connection rate limiting and even though 'max_token' is set to 1, it allows 2 requests to go through
- one on each connection. This is in contrast to the 'RequestOk' test above where only 1 request is
allowed (across the process) for the same configuration.
*/
TEST_F(FilterTest, RequestRateLimitedPerConnection) {
  setup(fmt::format(config_yaml, "false", "1", "true", "\"OFF\"", "false", "429"));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code code, absl::string_view body,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                   absl::string_view details) {
        EXPECT_EQ(Http::Code::TooManyRequests, code);
        EXPECT_EQ("local_rate_limited", body);

        Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
        modify_headers(response_headers);
        EXPECT_EQ("true", response_headers.get(Http::LowerCaseString("x-test-rate-limit"))[0]
                              ->value()
                              .getStringView());

        EXPECT_EQ(grpc_status, std::nullopt);
        EXPECT_EQ(details, "local_rate_limited");
      });

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto expected_headers = Http::TestRequestHeaderMapImpl();

  EXPECT_EQ(request_headers, expected_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
  EXPECT_EQ(4U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestRateLimitedButNotEnforced) {
  setup(fmt::format(config_yaml, "false", "0", "false", "\"OFF\"", "false", "429"), true, false);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _)).Times(0);

  auto request_headers = Http::TestRequestHeaderMapImpl();
  Http::TestRequestHeaderMapImpl expected_headers{
      {"x-local-ratelimited", "true"},
  };
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers, expected_headers);
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestRateLimitedXRateLimitHeaders) {
  setup(fmt::format(config_yaml, "false", "1", "false", "DRAFT_VERSION_03", "false", "429"));

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_EQ("1", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->encodeHeaders(response_headers, false));
  EXPECT_EQ("1", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(FilterTest, RequestRateLimitedXRateLimitHeadersWithoutRunningDecodeHeaders) {
  setup(fmt::format(config_yaml, "false", "1", "false", "DRAFT_VERSION_03", "false", "429"));

  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_EQ("", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("", response_headers.get_("x-ratelimit-remaining"));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->encodeHeaders(response_headers, false));
  EXPECT_EQ("", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("", response_headers.get_("x-ratelimit-remaining"));
}

static constexpr absl::string_view descriptor_config_yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: {}
  tokens_per_fill: 1
  fill_interval: 60s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_headers_to_add:
  - append_action: OVERWRITE_IF_EXISTS_OR_ADD
    header:
      key: x-test-rate-limit
      value: 'true'
local_rate_limit_per_downstream_connection: true
enable_x_ratelimit_headers: {}
descriptors:
- entries:
   - key: hello
     value: world
   - key: foo
     value: bar
  token_bucket:
    max_tokens: 10
    tokens_per_fill: 10
    fill_interval: 60s
- entries:
   - key: foo2
     value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: 1
    fill_interval: 60s
stage: {}
  )";

static constexpr absl::string_view inlined_descriptor_config_yaml = R"(
stat_prefix: test
token_bucket:
  # Big global token bucket to ensure that the request
  # is not rate limited by the global token bucket.
  max_tokens: 100000
  tokens_per_fill: 100000
  fill_interval: 1s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
   - key: foo2
     value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
rate_limits:
- actions:
  - header_value_match:
      descriptor_key: foo2
      descriptor_value: bar2
      headers:
      - name: x-header-name
        string_match:
          exact: test_value
  )";

static constexpr absl::string_view inlined_descriptor_config_yaml_with_custom_hits_addend = R"(
stat_prefix: test
token_bucket:
  # Big global token bucket to ensure that the request
  # is not rate limited by the global token bucket.
  max_tokens: 100000
  tokens_per_fill: 100000
  fill_interval: 1s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
   - key: foo2
     value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: {}
    fill_interval: {}
rate_limits:
- actions:
  - header_value_match:
      descriptor_key: foo2
      descriptor_value: bar2
      headers:
      - name: x-header-name
        string_match:
          exact: test_value_1
  hits_addend:
    format: "%BYTES_RECEIVED%"
- actions:
  - header_value_match:
      descriptor_key: foo2
      descriptor_value: bar2
      headers:
      - name: x-header-name
        string_match:
          exact: test_value_2
  hits_addend:
    number: 5
enable_retry_after_header: {}
  )";

static constexpr absl::string_view consume_default_token_config_yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: {}
  tokens_per_fill: 1
  fill_interval: 60s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_headers_to_add:
  - append_action: OVERWRITE_IF_EXISTS_OR_ADD
    header:
      key: x-test-rate-limit
      value: 'true'
local_rate_limit_per_downstream_connection: true
always_consume_default_token_bucket: {}
descriptors:
- entries:
   - key: hello
     value: world
   - key: foo
     value: bar
  token_bucket:
    max_tokens: 10
    tokens_per_fill: 10
    fill_interval: 60s
- entries:
   - key: foo2
     value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: 1
    fill_interval: 60s
stage: {}
  )";

static constexpr absl::string_view descriptor_vh_config_yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: {}
  tokens_per_fill: 1
  fill_interval: 60s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_headers_to_add:
  - append_action: OVERWRITE_IF_EXISTS_OR_ADD
    header:
      key: x-test-rate-limit
      value: 'true'
local_rate_limit_per_downstream_connection: true
enable_x_ratelimit_headers: {}
descriptors:
- entries:
   - key: hello
     value: world
   - key: foo
     value: bar
  token_bucket:
    max_tokens: 10
    tokens_per_fill: 10
    fill_interval: 60s
- entries:
   - key: foo2
     value: bar2
  token_bucket:
    max_tokens: {}
    tokens_per_fill: 1
    fill_interval: 60s
stage: {}
vh_rate_limits: {}
  )";

class DescriptorFilterTest : public FilterTest {
public:
  DescriptorFilterTest() = default;

  void setUpTest(const std::string& yaml) {
    setup(yaml);
    decoder_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.clear();
    decoder_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_
        .emplace_back(route_rate_limit_);
    decoder_callbacks_.route_->virtual_host_->rate_limit_policy_.rate_limit_policy_entry_.clear();
    decoder_callbacks_.route_->virtual_host_->rate_limit_policy_.rate_limit_policy_entry_
        .emplace_back(vh_rate_limit_);
  }

  std::vector<RateLimit::Descriptor> descriptor_{{{{"foo2", "bar2"}}}};
  std::vector<RateLimit::Descriptor> descriptor_first_match_{{
      {{
          {"hello", "world"},
          {"foo", "bar"},
      }},
      {{{"foo2", "bar2"}}},
  }};
  std::vector<RateLimit::Descriptor> descriptor_not_found_{{{{"foo", "bar"}}}};
  NiceMock<Router::MockRateLimitPolicyEntry> route_rate_limit_;
  NiceMock<Router::MockRateLimitPolicyEntry> vh_rate_limit_;
};

TEST_F(DescriptorFilterTest, NoRouteEntry) {
  setup(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_F(DescriptorFilterTest, NoCluster) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  decoder_callbacks_.cluster_info_ = nullptr;

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_F(DescriptorFilterTest, DisabledInRoute) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  route_rate_limit_.disable_key_ = "disabled";

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorRequestOk) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorRequestRatelimited) {
  setUpTest(fmt::format(descriptor_config_yaml, "0", "\"OFF\"", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorNotFound) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_not_found_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorNotFoundWithConsumeDefaultTokenTrue) {
  setUpTest(fmt::format(consume_default_token_config_yaml, "0", "true", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_not_found_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorWithConsumeDefaultTokenTrue) {
  setUpTest(fmt::format(consume_default_token_config_yaml, "0", "true", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorWithConsumeDefaultTokenFalse) {
  setUpTest(fmt::format(consume_default_token_config_yaml, "0", "false", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorNotFoundWithConsumeDefaultTokenFalse) {
  setUpTest(fmt::format(consume_default_token_config_yaml, "0", "false", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_not_found_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorBothMatch) {
  // Request should also be rate limited as it should match both descriptors and global token.
  setUpTest(fmt::format(descriptor_config_yaml, "0", "\"OFF\"", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_first_match_));

  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, DEPRECATED_FEATURE_TEST(RouteDescriptorWithStageConfig)) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "1"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(1));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorRequestRatelimitedXRateLimitHeaders) {
  setUpTest(fmt::format(descriptor_config_yaml, "0", "DRAFT_VERSION_03", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest,
       RouteDescriptorRequestRatelimitedXRateLimitHeadersButDescriptorDisabled) {
  setUpTest(fmt::format(descriptor_config_yaml, "0", "DRAFT_VERSION_03", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));
  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::OFF;
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("x-ratelimit-limit")).empty());
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("x-ratelimit-remaining")).empty());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, RouteDescriptorRequestRatelimitedWithoutXRateLimitHeaders) {
  setUpTest(fmt::format(descriptor_config_yaml, "0", "\"OFF\"", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("x-ratelimit-limit")).empty());
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("x-ratelimit-remaining")).empty());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest,
       RouteDescriptorRequestRatelimitedWithoutXRateLimitHeadersButDescriptorEnabled) {
  setUpTest(fmt::format(descriptor_config_yaml, "0", "\"OFF\"", "0", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));
  descriptor_[0].x_ratelimit_option_ = envoy::config::route::v3::RateLimit::DRAFT_VERSION_03;
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  auto request_headers = Http::TestRequestHeaderMapImpl();
  auto response_headers = Http::TestResponseHeaderMapImpl();

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-limit"));
  EXPECT_EQ("0", response_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enabled"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(DescriptorFilterTest, NoVHRateLimitOption) {
  setUpTest(fmt::format(descriptor_config_yaml, "1", "\"OFF\"", "1", "0"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the route rate limit is used when VhRateLimitsOptions::OVERRIDE and route rate limit
// is set
TEST_F(DescriptorFilterTest, OverrideVHRateLimitOptionWithRouteRateLimitSet) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "OVERRIDE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::OVERRIDE is set and
// route rate limit is empty
TEST_F(DescriptorFilterTest, OverrideVHRateLimitOptionWithoutRouteRateLimit) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "OVERRIDE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, empty())
      .WillOnce(Return(true));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::INCLUDE is set and route
// rate limit is empty
TEST_F(DescriptorFilterTest,
       DEPRECATED_FEATURE_TEST(IncludeVHRateLimitOptionWithOnlyVHRateLimitSet)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "INCLUDE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the virtual host rate limit is used when VhRateLimitsOptions::INCLUDE and route rate
// limit is set
TEST_F(DescriptorFilterTest,
       DEPRECATED_FEATURE_TEST(IncludeVHRateLimitOptionWithRouteAndVHRateLimitSet)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "INCLUDE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the route rate limit is used when VhRateLimitsOptions::IGNORE and route rate limit is
// set
TEST_F(DescriptorFilterTest,
       DEPRECATED_FEATURE_TEST(IgnoreVHRateLimitOptionWithRouteRateLimitSet)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "IGNORE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that no rate limit is used when VhRateLimitsOptions::IGNORE is set and route rate limit
// empty
TEST_F(DescriptorFilterTest,
       DEPRECATED_FEATURE_TEST(IgnoreVHRateLimitOptionWithOutRouteRateLimit)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "IGNORE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0))
      .Times(0);

  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

// Tests that the virtual host rate limit is used when includeVirtualHostRateLimits is used
TEST_F(DescriptorFilterTest, DEPRECATED_FEATURE_TEST(IncludeVirtualHostRateLimitsSetTrue)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "1", "\"OFF\"", "1", "0", "IGNORE"));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, includeVirtualHostRateLimits())
      .WillOnce(Return(true));

  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(0));

  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  auto headers = Http::TestRequestHeaderMapImpl();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(DescriptorFilterTest, UseInlinedRateLimitConfig) {
  setUpTest(fmt::format(inlined_descriptor_config_yaml, 1, 1, "60s"));

  auto headers = Http::TestRequestHeaderMapImpl();
  // Requests will not be blocked because the requests don't match any descriptor and
  // the global token bucket has enough tokens.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

  headers.setCopy(Http::LowerCaseString("x-header-name"), "test_value");

  // Only one request is allowed in 60s for the matched request.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(DescriptorFilterTest, InlinedRequestOnlyActionsSkipCompletionWork) {
  setUpTest(fmt::format(inlined_descriptor_config_yaml, 2, 1, "60s"));
  EXPECT_TRUE(config_->hasRateLimitConfigs());
  EXPECT_FALSE(config_->hasStreamDoneActions());
  Http::TestRequestHeaderMapImpl headers{{"x-header-name", "test_value"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
  expectRemaining(1);

  // Completion skips header and stream info lookups and route-policy traversal.
  EXPECT_CALL(decoder_callbacks_, requestHeaders()).Times(0);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).Times(0);
  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(_))
      .Times(0);
  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(_))
      .Times(0);
  filter_->onDestroy();
  expectRemaining(1);
}

TEST_F(DescriptorFilterTest, UseInlinedRateLimitConfigWithCustomHitsAddend) {
  setUpTest(
      fmt::format(inlined_descriptor_config_yaml_with_custom_hits_addend, 119, 119, "60s", false));

  auto headers = Http::TestRequestHeaderMapImpl();

  // Requests will not be blocked because the requests don't match any descriptor and
  // the global token bucket has enough tokens.
  for (size_t i = 0; i < 120; i++) {
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  }

  decoder_callbacks_.stream_info_.bytes_received_ = 100;

  {
    headers.setCopy(Http::LowerCaseString("x-header-name"), "test_value_1");

    // 119 -> 19.
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  }

  {
    headers.setCopy(Http::LowerCaseString("x-header-name"), "test_value_2");

    // 19 -> 14.
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

    // 14 -> 9.
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

    // 9 -> 4.
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

    // No enough tokens.
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  }
}

// A formatted request-path cost below one, here %BYTES_RECEIVED% before any body arrives, charges
// one token as a cost of one does, so the descriptor admits two requests and rejects the third.
TEST_F(DescriptorFilterTest, FormattedZeroCostChargesOneToken) {
  setUpTest(
      fmt::format(inlined_descriptor_config_yaml_with_custom_hits_addend, 2, 2, "60s", false));
  decoder_callbacks_.stream_info_.bytes_received_ = 0;
  auto headers = Http::TestRequestHeaderMapImpl();
  headers.setCopy(Http::LowerCaseString("x-header-name"), "test_value_1");

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

// The runtime guard restores the older behavior, which rejects a request whose cost is zero.
TEST_F(DescriptorFilterTest, FormattedZeroCostRejectedWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.local_ratelimit_zero_cost_probe", "false"}});
  setUpTest(
      fmt::format(inlined_descriptor_config_yaml_with_custom_hits_addend, 2, 2, "60s", false));
  decoder_callbacks_.stream_info_.bytes_received_ = 0;
  auto headers = Http::TestRequestHeaderMapImpl();
  headers.setCopy(Http::LowerCaseString("x-header-name"), "test_value_1");

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(DescriptorFilterTest, RetryAfterHeaderClampsZeroResetToOne) {
  setUpTest(fmt::format(inlined_descriptor_config_yaml_with_custom_hits_addend, 1, 1, "60s", true));

  auto headers = Http::TestRequestHeaderMapImpl{{"x-header-name", "test_value_2"}};

  // The bucket has one token, but this request consumes five. The request is rejected while
  // nextTokenAvailable() is zero because a token is already available.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);
        EXPECT_EQ("1", response_headers.get_("retry-after"));
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(FilterTest, RequestRateLimitedWithRetryAfterHeader) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "true", "429"));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);
        // The bucket refills one token every 1000 seconds, so that is when the next token is
        // available.
        EXPECT_EQ("1000", response_headers.get_("retry-after"));
      });

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(FilterTest, RequestRateLimitedPreservesCustomRetryAfterHeader) {
  setup(std::string(custom_retry_after_config_yaml));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);
        EXPECT_EQ("120", response_headers.get_("retry-after"));
      });

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(FilterTest, RequestRateLimitedWithoutRetryAfterHeaderByDefault) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);
        EXPECT_TRUE(response_headers.get(Http::LowerCaseString("retry-after")).empty());
      });

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(FilterTest, RequestAllowedWithoutRetryAfterHeader) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "true", "429"));

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("retry-after")).empty());
}

TEST_F(FilterTest, RequestRateLimitedWithoutRetryAfterHeaderWhenNotEnforced) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "true", "429"), true, false);

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
      .Times(0);

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(request_headers, false));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "429"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->encodeHeaders(response_headers, false));
  EXPECT_TRUE(response_headers.get(Http::LowerCaseString("retry-after")).empty());
}

TEST_F(FilterTest, RequestRateLimitedWithoutRetryAfterHeaderForNon429Status) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "true", "503"));

  EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        Http::TestResponseHeaderMapImpl response_headers;
        modify_headers(response_headers);
        EXPECT_TRUE(response_headers.get(Http::LowerCaseString("retry-after")).empty());
      });

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(FilterTest, StreamDoneWithoutDescriptorsDoesNotConsumeDefaultBucket) {
  setup(fmt::format(config_yaml, "false", "2", "false", "\"OFF\"", "false", "429"));
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
  filter_->onDestroy();
  expectRemaining(1);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(headers, true));
  filter_2_->onDestroy();
  expectRemaining(0);
}

class StreamDoneFilterTest : public FilterTest, public testing::WithParamInterface<bool> {
public:
  void setupStreamDone(const std::string& format = "%RESP(x-cost)%", bool enabled = true,
                       bool refund = false,
                       std::optional<uint64_t> request_hits_addend = std::nullopt) {
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit config;
    TestUtility::loadFromYaml(fmt::format(inlined_descriptor_config_yaml, 6, 1, "1000s"), config);
    config.mutable_token_bucket()->set_max_tokens(2);
    config.set_local_rate_limit_per_downstream_connection(GetParam());
    config.mutable_rate_limits()->Clear();
    auto* request_limit = config.add_rate_limits();
    auto* action = request_limit->add_actions()->mutable_generic_key();
    action->set_descriptor_key("foo2");
    action->set_descriptor_value("bar2");
    auto* completion_limit = config.add_rate_limits();
    *completion_limit = *request_limit;
    completion_limit->set_apply_on_stream_done(true);
    completion_limit->mutable_hits_addend()->set_format(format);
    completion_limit->mutable_hits_addend()->set_is_negative_hits(refund);
    if (request_hits_addend.has_value()) {
      request_limit->mutable_hits_addend()->mutable_number()->set_value(*request_hits_addend);
    }
    setup(MessageUtil::getJsonStringFromMessageOrError(config), enabled);
  }
};

INSTANTIATE_TEST_SUITE_P(PerConnection, StreamDoneFilterTest, testing::Bool());

TEST_P(StreamDoneFilterTest, ChargesResponseUsageAtCompletion) {
  setupStreamDone();
  EXPECT_TRUE(config_->hasStreamDoneActions());
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"x-cost", "5"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  // Encoding the response has not charged completion usage.
  expectRemaining(5);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  filter_->onDestroy();
  expectRemaining(0);
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));

  // The next stream enforces the updated process or connection budget.
  auto next_filter = std::make_shared<Filter>(config_);
  next_filter->setDecoderFilterCallbacks(decoder_callbacks_);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            next_filter->decodeHeaders(request_headers, true));
}

// A request path that costs zero only checks the budget that stream completion charges. It admits
// the request without consuming while the budget lasts, and denies the next one once it is spent.
TEST_P(StreamDoneFilterTest, ZeroCostRequestChecksBudgetChargedAtCompletion) {
  setupStreamDone("%RESP(x-cost)%", true, false, /*request_hits_addend=*/0);
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"x-cost", "6"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  // The check consumed nothing.
  expectRemaining(6);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  expectRemaining(0);
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));

  auto next_filter = std::make_shared<Filter>(config_);
  next_filter->setDecoderFilterCallbacks(decoder_callbacks_);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            next_filter->decodeHeaders(request_headers, true));
}

TEST_P(StreamDoneFilterTest, CompletionUsesPerRouteConfig) {
  setupStreamDone();
  auto per_route_config = config_;
  setup(fmt::format(config_yaml, "false", "100", "false", "\"OFF\"", "false", "429"));
  EXPECT_CALL(decoder_callbacks_, perFilterConfigs())
      .WillOnce(Return(Router::RouteSpecificFilterConfigs{per_route_config.get()}));
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "5"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  expectRemaining(0);
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.ok"));
}

TEST_P(StreamDoneFilterTest, CompletionCanRefundUsage) {
  setupStreamDone("%RESP(x-cost)%", true, true);
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "2"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  expectRemaining(5);
  filter_->onDestroy();
  expectRemaining(6);
}

TEST_P(StreamDoneFilterTest, UsesFinalStreamInfoWithoutResponseHeaders) {
  setupStreamDone("%BYTES_SENT%");
  Http::TestRequestHeaderMapImpl headers;
  setStreamHeaders(&headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
  decoder_callbacks_.stream_info_.bytes_sent_ = 4;
  filter_->onDestroy();
  expectRemaining(1);
}

TEST_P(StreamDoneFilterTest, ChargesStreamInfoUsageForLocallyRateLimitedRequest) {
  setupStreamDone("%BYTES_SENT%");
  Http::TestRequestHeaderMapImpl request_headers;
  setStreamHeaders(&request_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  filter_->onDestroy();

  // Tokens are (time_now - time_old) * fill_rate_; step past the floating-point boundary.
  simTime().advanceTimeWait(std::chrono::microseconds(1));
  Filter second_filter(config_);
  second_filter.setDecoderFilterCallbacks(decoder_callbacks_);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            second_filter.decodeHeaders(request_headers, true));
  second_filter.onDestroy();

  // The default bucket is empty; descriptor tokens remain. Reuse callbacks so all three streams
  // share the connection bucket too.
  filter_2_->setDecoderFilterCallbacks(decoder_callbacks_);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, true));
  expectRemaining(3);

  Http::TestResponseHeaderMapImpl response_headers{{":status", "429"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->encodeHeaders(response_headers, true));
  decoder_callbacks_.stream_info_.bytes_sent_ = 2;
  filter_2_->onDestroy();
  // Like global rate limiting, completion charges local-response usage.
  expectRemaining(1);
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
}

TEST_P(StreamDoneFilterTest, InvalidResponseCostDoesNotChargeAgain) {
  setupStreamDone();
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "invalid"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  expectRemaining(5);
  if (!GetParam()) {
    // Tokens are (time_now - time_old) * fill_rate_; step past the floating-point boundary.
    simTime().advanceTimeWait(std::chrono::microseconds(1));
    EXPECT_TRUE(config_->requestAllowed({}).allowed);
    EXPECT_FALSE(config_->requestAllowed({}).allowed);
  }
}

TEST_P(StreamDoneFilterTest, MissingResponseCostDoesNotChargeAgain) {
  setupStreamDone();
  Http::TestRequestHeaderMapImpl request_headers;
  setStreamHeaders(&request_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  filter_->onDestroy();
  expectRemaining(5);
}

TEST_P(StreamDoneFilterTest, EmptyCompletionUsageDoesNotSkipLaterPolicy) {
  envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit config;
  TestUtility::loadFromYaml(fmt::format(inlined_descriptor_config_yaml, 6, 1, "1000s"), config);
  config.set_local_rate_limit_per_downstream_connection(GetParam());
  config.clear_rate_limits();
  for (const auto* format : {"%RESP(x-empty-cost)%", "%RESP(x-cost)%"}) {
    auto* policy = config.add_rate_limits();
    auto* action = policy->add_actions()->mutable_generic_key();
    action->set_descriptor_key("foo2");
    action->set_descriptor_value("bar2");
    policy->set_apply_on_stream_done(true);
    policy->mutable_hits_addend()->set_format(format);
  }
  setup(MessageUtil::getJsonStringFromMessageOrError(config));

  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-empty-cost", ""}, {"x-cost", "3"}};
  setStreamHeaders(&request_headers, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();

  // The valid policy charges three tokens; a one-token request leaves two.
  RateLimit::Descriptor descriptor;
  descriptor.entries_ = {{"foo2", "bar2"}};
  expectRemainingAfterRequest({&descriptor, 1}, 2);
}

TEST_P(StreamDoneFilterTest, CompletionUsesRequestHeadersAtStreamDone) {
  static constexpr absl::string_view yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: 100
  tokens_per_fill: 1
  fill_interval: 1000s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
local_rate_limit_per_downstream_connection: {}
descriptors:
- entries:
  - key: tenant
    value: public
  token_bucket:
    max_tokens: 6
    tokens_per_fill: 1
    fill_interval: 1000s
- entries:
  - key: tenant
    value: internal
  token_bucket:
    max_tokens: 6
    tokens_per_fill: 1
    fill_interval: 1000s
rate_limits:
- actions:
  - request_headers:
      header_name: x-tenant
      descriptor_key: tenant
- actions:
  - request_headers:
      header_name: x-tenant
      descriptor_key: tenant
  apply_on_stream_done: true
  hits_addend:
    format: "%RESP(x-cost)%"
)";
  setup(fmt::format(yaml, GetParam()));
  RateLimit::Descriptor public_descriptor;
  public_descriptor.entries_ = {{"tenant", "public"}};
  RateLimit::Descriptor internal_descriptor;
  internal_descriptor.entries_ = {{"tenant", "internal"}};
  Http::TestRequestHeaderMapImpl request_headers{{"x-tenant", "public"}};
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "3"}};
  setStreamHeaders(&request_headers, &response_headers);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  expectRemaining(5);
  // A later filter or route rewrites the identity header before completion.
  request_headers.setCopy(Http::LowerCaseString("x-tenant"), "internal");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  // As in global rate limiting, completion charges the descriptor derived at stream completion.
  expectRemainingAfterRequest({&public_descriptor, 1}, 4);
  expectRemainingAfterRequest({&internal_descriptor, 1}, 2);

  // Removing the identity header leaves completion with no descriptor to charge.
  Filter next_filter(config_);
  next_filter.setDecoderFilterCallbacks(decoder_callbacks_);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, next_filter.decodeHeaders(request_headers, true));
  request_headers.remove(Http::LowerCaseString("x-tenant"));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, next_filter.encodeHeaders(response_headers, true));
  next_filter.onDestroy();
  expectRemainingAfterRequest({&internal_descriptor, 1}, 0);
}

TEST_P(StreamDoneFilterTest, DisabledOrNotDecodedDoesNotAccount) {
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "5"}};
  setStreamHeaders(&request_headers, &response_headers);
  setupStreamDone();
  filter_->onDestroy();
  setupStreamDone("%RESP(x-cost)%", false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enabled"));
  // Neither the undecoded nor the disabled stream charged the completion cost.
  RateLimit::Descriptor descriptor;
  descriptor.entries_ = {{"foo2", "bar2"}};
  expectRemainingAfterRequest({&descriptor, 1}, 5);
}

TEST_P(StreamDoneFilterTest, MissingStreamRequestHeadersDoesNotAccount) {
  setupStreamDone();
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "5"}};
  setStreamHeaders(nullptr, &response_headers);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, true));
  filter_->onDestroy();
  expectRemaining(5);
}

TEST_F(DescriptorFilterTest, DEPRECATED_FEATURE_TEST(RouteAndVirtualHostIgnoreApplyOnStreamDone)) {
  setUpTest(fmt::format(descriptor_vh_config_yaml, "5", "\"OFF\"", "5", "0", "INCLUDE"));
  ON_CALL(route_rate_limit_, applyOnStreamDone()).WillByDefault(Return(true));
  ON_CALL(vh_rate_limit_, applyOnStreamDone()).WillByDefault(Return(true));
  // Route and virtual-host entries apply on the request path regardless of apply_on_stream_done.
  EXPECT_CALL(route_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  EXPECT_CALL(vh_rate_limit_, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(descriptor_));
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
  expectRemaining(4);

  // Completion does not traverse route or virtual-host policies again.
  EXPECT_CALL(decoder_callbacks_, requestHeaders()).Times(0);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).Times(0);
  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(_))
      .Times(0);
  EXPECT_CALL(decoder_callbacks_.route_->virtual_host_->rate_limit_policy_,
              getApplicableRateLimit(_))
      .Times(0);
  filter_->onDestroy();
  expectRemaining(4);
}

TEST_F(FilterTest, StatsAreTagged) {
  setup(fmt::format(config_yaml, "false", "1", "false", "\"OFF\"", "false", "429"));
  const Stats::Counter& enabled = config_->stats().enabled_;
  EXPECT_EQ("test.http_local_rate_limit.enabled", enabled.name());
  EXPECT_EQ("http_local_rate_limit.enabled", enabled.tagExtractedName());
  ASSERT_EQ(1U, enabled.tags().size());
  EXPECT_EQ("envoy.local_http_ratelimit_prefix", enabled.tags()[0].name_);
  EXPECT_EQ("test", enabled.tags()[0].value_);
}

// Placeholder: the descriptor key of the level.
static constexpr absl::string_view override_option_level_yaml = R"(
stat_prefix: test
token_bucket:
  max_tokens: 100000
  tokens_per_fill: 100000
  fill_interval: 1s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
  - key: generic_key
    value: {0}
  token_bucket:
    max_tokens: 100000
    tokens_per_fill: 1
    fill_interval: 60s
rate_limits:
- actions:
  - generic_key:
      descriptor_value: {0}
  )";

class RateLimitsOverrideOptionFilterTest : public FilterTest {
public:
  static constexpr auto Unspecified =
      envoy::extensions::common::ratelimit::v3::RATE_LIMITS_OVERRIDE_OPTION_UNSPECIFIED;
  static constexpr auto MostSpecificOnly =
      envoy::extensions::common::ratelimit::v3::MOST_SPECIFIC_ONLY;
  static constexpr auto AllLevels = envoy::extensions::common::ratelimit::v3::ALL_LEVELS;

  struct Level {
    envoy::extensions::common::ratelimit::v3::RateLimitsOverrideOption option{Unspecified};
    uint32_t max_tokens{100000};
    bool shadow_mode{};
    bool rate_limits{true};
    bool per_connection{};
    // Adds an apply_on_stream_done rate limit charging the x-cost response header.
    bool stream_done{};
    bool peek{};
    std::string response_consumer_name{};
    bool default_token_bucket{true};
  };

  void setUpTest(const Level& filter_level, const Level& vh_level, const Level& route_level) {
    EXPECT_CALL(
        factory_context_.runtime_loader_.snapshot_,
        featureEnabled(absl::string_view("test_enabled"),
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100))))
        .WillRepeatedly(testing::Return(true));
    EXPECT_CALL(
        factory_context_.runtime_loader_.snapshot_,
        featureEnabled(absl::string_view("test_enforced"),
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100))))
        .WillRepeatedly(testing::Return(true));
    ON_CALL(decoder_callbacks_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));
    ON_CALL(decoder_callbacks_2_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));

    config_ = makeConfig("filter-key", filter_level);
    vh_config_ = makeConfig("vh-key", vh_level);
    route_config_ = makeConfig("route-key", route_level);
    filter_ = std::make_shared<Filter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_2_ = std::make_shared<Filter>(config_);
    filter_2_->setDecoderFilterCallbacks(decoder_callbacks_2_);
    for (auto* callbacks : {&decoder_callbacks_, &decoder_callbacks_2_}) {
      ON_CALL(*callbacks, perFilterConfigs())
          .WillByDefault(
              Return(Router::RouteSpecificFilterConfigs{vh_config_.get(), route_config_.get()}));
    }
  }

  std::shared_ptr<FilterConfig> makeConfig(absl::string_view key, const Level& level) {
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit config;
    TestUtility::loadFromYaml(fmt::format(override_option_level_yaml, key), config);
    config.set_rate_limits_override_option(level.option);
    config.mutable_descriptors(0)->mutable_token_bucket()->set_max_tokens(level.max_tokens);
    config.mutable_descriptors(0)->set_shadow_mode(level.shadow_mode);
    if (!level.rate_limits) {
      config.clear_rate_limits();
    }
    if (!level.default_token_bucket) {
      config.clear_token_bucket();
    }
    config.set_local_rate_limit_per_downstream_connection(level.per_connection);
    if (level.stream_done) {
      auto* completion_limit = config.add_rate_limits();
      *completion_limit = config.rate_limits(0);
      completion_limit->set_apply_on_stream_done(true);
      completion_limit->mutable_hits_addend()->set_format("%RESP(x-cost)%");
    }
    if (level.peek) {
      config.set_request_mode(
          envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit::PEEK);
    }
    if (!level.response_consumer_name.empty()) {
      auto* rc = config.mutable_response_consumer();
      rc->set_name(level.response_consumer_name);
      EXPECT_TRUE(rc->mutable_typed_config()->PackFrom(Protobuf::Struct{}));
    }
    absl::Status creation_status = absl::OkStatus();
    auto filter_config = std::make_shared<FilterConfig>(config, factory_context_,
                                                        *stats_.rootScope(), creation_status);
    EXPECT_TRUE(creation_status.ok()) << creation_status.message();
    return filter_config;
  }

  // Sends two requests and returns the status of the second one.
  Http::FilterHeadersStatus sendTwoRequests() {
    Http::TestRequestHeaderMapImpl request_headers;
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
    return filter_2_->decodeHeaders(request_headers, false);
  }

  std::shared_ptr<FilterConfig> route_config_;
  std::shared_ptr<FilterConfig> vh_config_;
};

TEST_F(RateLimitsOverrideOptionFilterTest, UnspecifiedUsesMostSpecificOnly) {
  setUpTest({.max_tokens = 1}, {.max_tokens = 1}, {});
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, NoDefaultTokenBucketEnforcesMatchedDescriptor) {
  setUpTest({}, {}, {.max_tokens = 1, .default_token_bucket = false});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, NoDefaultTokenBucketAllowsUnmatchedRequests) {
  setUpTest({}, {},
            {.option = MostSpecificOnly,
             .max_tokens = 1,
             .rate_limits = false,
             .default_token_bucket = false});
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());
  EXPECT_EQ(2U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsReportsBucketOfLessSpecificLevel) {
  setUpTest({}, {.max_tokens = 5},
            {.option = AllLevels, .rate_limits = false, .default_token_bucket = false});
  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  expectRemaining(4);
}

TEST_F(RateLimitsOverrideOptionFilterTest, UnspecifiedFallsBackToLegacyRouteRateLimits) {
  setUpTest({}, {}, {.max_tokens = 1, .rate_limits = false});
  NiceMock<Router::MockRateLimitPolicyEntry> route_rate_limit;
  decoder_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.clear();
  decoder_callbacks_.route_->route_entry_.rate_limit_policy_.rate_limit_policy_entry_.emplace_back(
      route_rate_limit);
  EXPECT_CALL(route_rate_limit, populateDescriptors(_, _, _, _))
      .WillOnce(testing::SetArgReferee<0>(
          std::vector<RateLimit::Descriptor>{{{{"generic_key", "route-key"}}}}));

  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
}

TEST_F(RateLimitsOverrideOptionFilterTest, OptionSetIgnoresLegacyRouteRateLimits) {
  setUpTest({}, {}, {.option = MostSpecificOnly, .max_tokens = 1, .rate_limits = false});
  EXPECT_CALL(decoder_callbacks_.route_->route_entry_.rate_limit_policy_, getApplicableRateLimit(_))
      .Times(0);
  EXPECT_CALL(decoder_callbacks_2_.route_->route_entry_.rate_limit_policy_,
              getApplicableRateLimit(_))
      .Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());
}

TEST_F(RateLimitsOverrideOptionFilterTest, MostSpecificNonUnspecifiedWins) {
  setUpTest({.option = AllLevels, .max_tokens = 1}, {.option = AllLevels, .max_tokens = 1},
            {.option = MostSpecificOnly});
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, MostSpecificOnlyRejected) {
  setUpTest({}, {}, {.option = MostSpecificOnly, .max_tokens = 1});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsAppliesLevelRateLimitsToLevelDescriptors) {
  // The vh-key descriptor only exists in the vh level config.
  setUpTest({}, {.option = AllLevels, .max_tokens = 1}, {});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsFromFilterLevelIncludesFilterLevel) {
  setUpTest({.option = AllLevels, .max_tokens = 1}, {}, {});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, InheritedOptionIgnoresPerConnection) {
  // The route level inherits the option, so its token bucket is shared across connections.
  setUpTest({}, {.option = MostSpecificOnly}, {.max_tokens = 1, .per_connection = true});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsShadowLevelDoesNotStopLessSpecificLevels) {
  // The vh level only rejects in shadow mode, the filter level enforces.
  setUpTest({.max_tokens = 1}, {.option = AllLevels, .max_tokens = 1, .shadow_mode = true}, {});
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.rate_limited"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.shadow_mode"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsShadowLevelOnly) {
  setUpTest({}, {.option = AllLevels, .max_tokens = 1, .shadow_mode = true}, {});
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.shadow_mode"));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsChargesStreamDoneOnLessSpecificLevel) {
  setUpTest({}, {.option = AllLevels, .max_tokens = 3, .stream_done = true}, {});
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "5"}};
  setStreamHeaders(&request_headers, &response_headers);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  filter_->onDestroy();
  // The vh level bucket is drained by the completion charge.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(RateLimitsOverrideOptionFilterTest, MostSpecificOnlySkipsStreamDoneOnLessSpecificLevel) {
  setUpTest({}, {.max_tokens = 3, .stream_done = true}, {.option = MostSpecificOnly});
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers{{"x-cost", "5"}};
  setStreamHeaders(&request_headers, &response_headers);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  filter_->onDestroy();
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(request_headers, false));
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsWithoutStreamDoneSkipsCompletionWork) {
  setUpTest({}, {.option = AllLevels}, {});
  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_CALL(decoder_callbacks_, requestHeaders()).Times(0);
  filter_->onDestroy();
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsStreamDoneWithoutRequestHeaders) {
  setUpTest({}, {.option = AllLevels, .max_tokens = 3, .stream_done = true}, {});
  Http::TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  setStreamHeaders(nullptr);
  filter_->onDestroy();
  // Nothing is charged at completion.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(request_headers, false));
}

namespace {

struct RecordedConsumerCall {
  RateLimit::OverallStatus overall_status{RateLimit::OverallStatus::Ok};
  std::vector<RateLimit::Descriptor> descriptors;
  std::vector<RateLimit::DescriptorStatus> statuses;
};

class ConfigurableResponseConsumer : public RateLimit::ResponseConsumer {
public:
  ConfigurableResponseConsumer(std::shared_ptr<std::vector<RecordedConsumerCall>> calls,
                               RateLimit::ResponseConsumerResult result,
                               std::string header_to_set = "")
      : calls_(std::move(calls)), result_(result), header_to_set_(std::move(header_to_set)) {}

  RateLimit::ResponseConsumerResult consume(RateLimit::OverallStatus overall_status,
                                            absl::Span<const RateLimit::Descriptor> descriptors,
                                            absl::Span<const RateLimit::DescriptorStatus> statuses,
                                            Http::RequestHeaderMap& request_headers,
                                            StreamInfo::StreamInfo&) const override {
    calls_->push_back(RecordedConsumerCall{
        overall_status,
        std::vector<RateLimit::Descriptor>(descriptors.begin(), descriptors.end()),
        std::vector<RateLimit::DescriptorStatus>(statuses.begin(), statuses.end()),
    });
    if (!header_to_set_.empty()) {
      request_headers.setCopy(Http::LowerCaseString("x-consumer"), header_to_set_);
    }
    return result_;
  }

private:
  std::shared_ptr<std::vector<RecordedConsumerCall>> calls_;
  RateLimit::ResponseConsumerResult result_;
  std::string header_to_set_;
};

class ConfigurableResponseConsumerFactory : public RateLimit::ResponseConsumerFactory {
public:
  ConfigurableResponseConsumerFactory(std::string name,
                                      std::shared_ptr<std::vector<RecordedConsumerCall>> calls,
                                      RateLimit::ResponseConsumerResult result,
                                      std::string header_to_set = "",
                                      absl::Status failure_status = absl::OkStatus())
      : name_(std::move(name)), calls_(std::move(calls)), result_(result),
        header_to_set_(std::move(header_to_set)), failure_status_(std::move(failure_status)) {}

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  std::string name() const override { return name_; }

  absl::StatusOr<RateLimit::ResponseConsumerPtr>
  createResponseConsumerFromProto(const Protobuf::Message&,
                                  Server::Configuration::CommonFactoryContext&) override {
    if (!failure_status_.ok()) {
      return failure_status_;
    }
    return std::make_unique<ConfigurableResponseConsumer>(calls_, result_, header_to_set_);
  }

private:
  std::string name_;
  std::shared_ptr<std::vector<RecordedConsumerCall>> calls_;
  RateLimit::ResponseConsumerResult result_;
  std::string header_to_set_;
  absl::Status failure_status_;
};

} // namespace

TEST_F(DescriptorFilterTest, ConfigValidationForPeekAndResponseConsumer) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();

  // 1) response_consumer with CONSUME mode (default) is rejected.
  {
    ConfigurableResponseConsumerFactory ok_factory("test.valid_consumer", calls, {});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg_ok(ok_factory);
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
stat_prefix: test
response_consumer:
  name: test.valid_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig bad_consume(proto_config, factory_context_, *stats_.rootScope(), status);
    EXPECT_FALSE(status.ok());
    EXPECT_THAT(status.message(), testing::HasSubstr("PEEK"));
  }

  // 2) Unknown consumer name and failing consumer factory are rejected in PEEK mode.
  {
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit proto_config;
    TestUtility::loadFromYaml(R"EOF(
stat_prefix: test
request_mode: PEEK
response_consumer:
  name: unknown.consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF",
                              proto_config);
    absl::Status status = absl::OkStatus();
    FilterConfig bad_unknown(proto_config, factory_context_, *stats_.rootScope(), status);
    EXPECT_FALSE(status.ok());
    EXPECT_THAT(status.message(), testing::HasSubstr("type.googleapis.com/google.protobuf.Struct"));

    ConfigurableResponseConsumerFactory failing_factory(
        "test.failing_consumer", calls, {}, "", absl::InvalidArgumentError("bad consumer config"));
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg_fail(failing_factory);
    proto_config.mutable_response_consumer()->set_name("test.failing_consumer");
    status = absl::OkStatus();
    FilterConfig bad_factory(proto_config, factory_context_, *stats_.rootScope(), status);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.message(), "bad consumer config");

    // Malformed typed_config reports error via creation_status instead of throwing EnvoyException.
    proto_config.mutable_response_consumer()->mutable_typed_config()->set_value("\x0a\x05"
                                                                                "ab",
                                                                                4);
    status = absl::OkStatus();
    EXPECT_NO_THROW(FilterConfig(proto_config, factory_context_, *stats_.rootScope(), status));
    EXPECT_FALSE(status.ok());
  }

  // 3) PEEK config without token_bucket succeeds (and warns if descriptors/rules are missing).
  {
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit peek_per_route;
    TestUtility::loadFromYaml(R"EOF(
stat_prefix: test
request_mode: PEEK
descriptors:
- entries:
  - key: target
    value: m1
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
rate_limits:
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: m1
)EOF",
                              peek_per_route);
    absl::Status status = absl::OkStatus();
    FilterConfig ok_per_route(peek_per_route, factory_context_, *stats_.rootScope(), status);
    EXPECT_TRUE(status.ok()) << status.message();

    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit peek_no_descriptors;
    TestUtility::loadFromYaml("stat_prefix: test\nrequest_mode: PEEK\n", peek_no_descriptors);
    status = absl::OkStatus();
    FilterConfig ok_no_descriptors(peek_no_descriptors, factory_context_, *stats_.rootScope(),
                                   status);
    EXPECT_TRUE(status.ok()) << status.message();
  }
}

TEST_F(DescriptorFilterTest, PeekModeDoesNotConsumeOnRequestAndDeductsOnStreamDone) {
  static constexpr absl::string_view peek_yaml = R"EOF(
stat_prefix: test
request_mode: PEEK
always_consume_default_token_bucket: false
local_rate_limit_per_downstream_connection: {}
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
  - key: target
    value: m1
  token_bucket:
    max_tokens: 2
    tokens_per_fill: 2
    fill_interval: 60s
rate_limits:
- actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: m1
- apply_on_stream_done: true
  hits_addend:
    format: "%RESP(x-cost)%"
  actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: m1
)EOF";

  for (bool per_connection : {false, true}) {
    setup(fmt::format(peek_yaml, per_connection ? "true" : "false"));
    ON_CALL(decoder_callbacks_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));
    ON_CALL(decoder_callbacks_2_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));

    Http::TestRequestHeaderMapImpl req_headers;
    // Five consecutive request-path checks in PEEK mode never drain the 2-token bucket!
    for (int i = 0; i < 5; ++i) {
      EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));
    }

    // Now deduct 2 tokens on stream completion -> next PEEK sees 0 remaining and rejects with 429.
    Http::TestResponseHeaderMapImpl resp_headers{{"x-cost", "2"}};
    setStreamHeaders(&req_headers, &resp_headers);
    filter_->onDestroy();

    // Share the per-connection FilterState on decoder_callbacks_2_ when testing per_connection.
    if (per_connection) {
      ON_CALL(decoder_callbacks_2_, streamInfo())
          .WillByDefault(ReturnRef(decoder_callbacks_.stream_info_));
    }
    EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_2_->decodeHeaders(req_headers, false));
  }
}

TEST_F(DescriptorFilterTest, ResponseConsumerAllowOverridesPartialOverLimitAndClearsRouteCache) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory consumer_factory(
      "test.allow_consumer", calls,
      RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Allow,
                                        /*clear_route_cache=*/true},
      "routed");
  Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(consumer_factory);

  static constexpr absl::string_view consumer_yaml = R"EOF(
stat_prefix: test
request_mode: PEEK
enable_x_ratelimit_headers: DRAFT_VERSION_03
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
response_consumer:
  name: test.allow_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
descriptors:
- entries:
  - key: target
    value: exhausted
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
- entries:
  - key: target
    value: healthy
  token_bucket:
    max_tokens: 5
    tokens_per_fill: 5
    fill_interval: 60s
rate_limits:
- actions:
  - request_headers:
      header_name: x-t1
      descriptor_key: target
- actions:
  - request_headers:
      header_name: x-t2
      descriptor_key: target
- apply_on_stream_done: true
  actions:
  - request_headers:
      header_name: x-done
      descriptor_key: target
)EOF";

  setUpTest(std::string(consumer_yaml));
  // Drain `exhausted` via consumeDescriptors.
  std::vector<RateLimit::Descriptor> drain{{{{"target", "exhausted"}}}};
  config_->consumeDescriptors(drain);

  // Request 0a: no matching headers -> 0 descriptors produced -> passes through without consumer.
  Http::TestRequestHeaderMapImpl empty_headers;
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(empty_headers, false));
  EXPECT_TRUE(calls->empty());

  // Request 0b: descriptor produced, but unmatched by any bucket -> Unknown status, passes through.
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  Http::TestRequestHeaderMapImpl unmatched_headers{{"x-t1", "unknown_model"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(unmatched_headers, false));
  ASSERT_EQ(calls->size(), 1);
  EXPECT_EQ((*calls)[0].overall_status, RateLimit::OverallStatus::Ok);
  ASSERT_EQ((*calls)[0].statuses.size(), 1);
  EXPECT_EQ((*calls)[0].statuses[0].code, RateLimit::DescriptorStatus::Code::Unknown);

  // Request 1: [exhausted, healthy] -> raw OverLimit overridden to Allow + clearRouteCache!
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  Http::TestRequestHeaderMapImpl partial_headers{{"x-t1", "exhausted"}, {"x-t2", "healthy"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(partial_headers, false));
  ASSERT_EQ(calls->size(), 2);
  EXPECT_EQ((*calls)[1].overall_status, RateLimit::OverallStatus::OverLimit);
  ASSERT_EQ((*calls)[1].statuses.size(), 2);
  EXPECT_EQ((*calls)[1].statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
  EXPECT_EQ((*calls)[1].statuses[1].code, RateLimit::DescriptorStatus::Code::Ok);
  EXPECT_EQ(partial_headers.get_("x-consumer"), "routed");

  // Overridden request must NOT emit X-RateLimit-Remaining: 0 from the skipped bucket, and
  // records ok + over_limit_overridden (not rate_limited / enforced).
  Http::TestResponseHeaderMapImpl resp_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
  EXPECT_EQ("", resp_headers.get_("x-ratelimit-remaining"));
  EXPECT_EQ(3U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.over_limit_overridden"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.rate_limited"));
  EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.enforced"));

  // Request 2: only `healthy` -> raw Ok + Allow does NOT increment over_limit_overridden.
  EXPECT_CALL(decoder_callbacks_2_.downstream_callbacks_, clearRouteCache());
  Http::TestRequestHeaderMapImpl ok_headers{{"x-t2", "healthy"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_2_->decodeHeaders(ok_headers, false));
  ASSERT_EQ(calls->size(), 3);
  EXPECT_EQ((*calls)[2].overall_status, RateLimit::OverallStatus::Ok);
  EXPECT_EQ(4U, findCounter("test.http_local_rate_limit.ok"));
  EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.over_limit_overridden"));

  // Stream completion consumes the apply_on_stream_done bucket without invoking the consumer again.
  Http::TestRequestHeaderMapImpl done_headers{{"x-done", "healthy"}};
  setStreamHeaders(&done_headers, nullptr);
  filter_->onDestroy();
  EXPECT_EQ(calls->size(), 3);
}

TEST_F(DescriptorFilterTest, ResponseConsumerRejectAndDefaultAndShadowInteractions) {
  static constexpr absl::string_view yaml_tmpl = R"EOF(
stat_prefix: test
request_mode: PEEK
enable_x_ratelimit_headers: DRAFT_VERSION_03
enable_retry_after_header: true
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
request_headers_to_add_when_not_enforced:
- header:
    key: x-not-enforced
    value: "true"
response_consumer:
  name: {}
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
descriptors:
- entries:
  - key: target
    value: shadow_exhausted
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
  shadow_mode: true
- entries:
  - key: target
    value: enforced_exhausted
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
- entries:
  - key: target
    value: healthy
  token_bucket:
    max_tokens: 5
    tokens_per_fill: 5
    fill_interval: 60s
rate_limits:
- actions:
  - request_headers:
      header_name: x-target
      descriptor_key: target
- apply_on_stream_done: true
  actions:
  - request_headers:
      header_name: x-done
      descriptor_key: target
)EOF";

  // 1) Reject overrides shadow-only failure: sends 429 without leaking Retry-After or
  // X-RateLimit-* headers from the shadow bucket, skips shadow_mode pass-through, and skips
  // clearRouteCache on enforced 429.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory reject_factory(
        "test.reject_consumer", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Reject,
                                          /*clear_route_cache=*/true});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(reject_factory);

    setUpTest(fmt::format(yaml_tmpl, "test.reject_consumer"));
    std::vector<RateLimit::Descriptor> drain{{{{"target", "shadow_exhausted"}}}};
    config_->consumeDescriptors(drain);

    Http::TestRequestHeaderMapImpl req_headers{{"x-target", "shadow_exhausted"}};
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
        .WillOnce([](Http::Code, absl::string_view,
                     std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                     const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
          Http::TestResponseHeaderMapImpl reply_headers;
          modify_headers(reply_headers);
          EXPECT_EQ("", reply_headers.get_("retry-after"));
        });
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(req_headers, false));
    ASSERT_EQ(calls->size(), 1);
    EXPECT_EQ((*calls)[0].overall_status, RateLimit::OverallStatus::Ok);
    EXPECT_TRUE((*calls)[0].statuses[0].shadow_over_limit);
    EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.enforced"));
    EXPECT_EQ(0U, findCounter("test.http_local_rate_limit.shadow_mode"));

    Http::TestResponseHeaderMapImpl resp_headers;
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
    EXPECT_EQ("", resp_headers.get_("x-ratelimit-remaining"));

    // Stream completion never invokes the consumer and skips PEEK-mode charging on local 429.
    Http::TestRequestHeaderMapImpl done_headers{{"x-done", "healthy"}};
    setStreamHeaders(&done_headers, nullptr);
    filter_->onDestroy();
    EXPECT_EQ(calls->size(), 1);
    std::vector<RateLimit::Descriptor> healthy_desc{{{{"target", "healthy"}}}};
    auto healthy_res = config_->evaluateDescriptors(healthy_desc, nullptr);
    ASSERT_NE(nullptr, healthy_res.token_bucket_context);
    EXPECT_EQ(5U, healthy_res.token_bucket_context->remainingTokens());

    // Forced Reject on a raw Ok result: 429 without Retry-After or X-RateLimit-* headers.
    Http::TestRequestHeaderMapImpl ok_req{{"x-target", "healthy"}};
    EXPECT_CALL(decoder_callbacks_2_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _))
        .WillOnce([](Http::Code, absl::string_view,
                     std::function<void(Http::ResponseHeaderMap & headers)> modify_headers,
                     const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
          Http::TestResponseHeaderMapImpl reply_headers;
          modify_headers(reply_headers);
          EXPECT_EQ("", reply_headers.get_("retry-after"));
        });
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_2_->decodeHeaders(ok_req, false));
    Http::TestResponseHeaderMapImpl ok_resp_headers;
    EXPECT_EQ(Http::FilterHeadersStatus::Continue,
              filter_2_->encodeHeaders(ok_resp_headers, false));
    EXPECT_EQ("", ok_resp_headers.get_("x-ratelimit-remaining"));
  }

  // 2) When filter_enforced is false (dry-run), response_consumer is NOT invoked at all: no
  // forced rejection, no route-cache clear, and no consumer side effects on either Ok or
  // OverLimit evaluations; OverLimit still adds request_headers_to_add_when_not_enforced.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory reject_factory(
        "test.reject_not_enforced", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Reject,
                                          /*clear_route_cache=*/true});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(reject_factory);

    setup(fmt::format(yaml_tmpl, "test.reject_not_enforced"), /*enabled=*/true, /*enforced=*/false);
    std::vector<RateLimit::Descriptor> drain{{{{"target", "enforced_exhausted"}}}};
    config_->consumeDescriptors(drain);

    const uint64_t ok_before = findCounter("test.http_local_rate_limit.ok");
    const uint64_t rate_limited_before = findCounter("test.http_local_rate_limit.rate_limited");
    const uint64_t enforced_before = findCounter("test.http_local_rate_limit.enforced");
    const uint64_t overridden_before =
        findCounter("test.http_local_rate_limit.over_limit_overridden");

    // Healthy descriptor: continues as Ok, consumer is not invoked, no not-enforced header.
    Http::TestRequestHeaderMapImpl ok_req_headers{{"x-target", "healthy"}};
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(ok_req_headers, false));
    EXPECT_TRUE(calls->empty());
    EXPECT_EQ("", ok_req_headers.get_("x-not-enforced"));
    EXPECT_EQ(ok_before + 1, findCounter("test.http_local_rate_limit.ok"));

    // Exhausted enforced descriptor: continues as dry-run rate_limited, adds x-not-enforced,
    // and still does NOT invoke response_consumer.
    Http::TestRequestHeaderMapImpl limited_req_headers{{"x-target", "enforced_exhausted"}};
    EXPECT_CALL(decoder_callbacks_2_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(_, _, _, _, _)).Times(0);
    EXPECT_EQ(Http::FilterHeadersStatus::Continue,
              filter_2_->decodeHeaders(limited_req_headers, false));
    EXPECT_TRUE(calls->empty());
    EXPECT_EQ("true", limited_req_headers.get_("x-not-enforced"));
    EXPECT_EQ(rate_limited_before + 1, findCounter("test.http_local_rate_limit.rate_limited"));
    EXPECT_EQ(enforced_before, findCounter("test.http_local_rate_limit.enforced"));
    EXPECT_EQ(overridden_before, findCounter("test.http_local_rate_limit.over_limit_overridden"));
  }

  // 3) Default preserves normal shadow_mode behavior.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory default_factory(
        "test.default_consumer", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Default, false});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(default_factory);

    setUpTest(fmt::format(yaml_tmpl, "test.default_consumer"));
    std::vector<RateLimit::Descriptor> drain{{{{"target", "shadow_exhausted"}}}};
    config_->consumeDescriptors(drain);

    Http::TestRequestHeaderMapImpl req_headers{{"x-target", "shadow_exhausted"}};
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));
    EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.shadow_mode"));
  }

  // 4) Allow normalizes shadow-only failure to ok without incrementing over_limit_overridden,
  // rate_limited, or shadow_mode, and suppresses stale X-RateLimit-* headers from the shadow
  // bucket.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory allow_factory(
        "test.allow_shadow_consumer", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Allow,
                                          /*clear_route_cache=*/true});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(allow_factory);

    setUpTest(fmt::format(yaml_tmpl, "test.allow_shadow_consumer"));
    std::vector<RateLimit::Descriptor> drain{{{{"target", "shadow_exhausted"}}}};
    config_->consumeDescriptors(drain);

    const uint64_t ok_before = findCounter("test.http_local_rate_limit.ok");
    const uint64_t rate_limited_before = findCounter("test.http_local_rate_limit.rate_limited");
    const uint64_t shadow_before = findCounter("test.http_local_rate_limit.shadow_mode");
    const uint64_t overridden_before =
        findCounter("test.http_local_rate_limit.over_limit_overridden");

    Http::TestRequestHeaderMapImpl req_headers{{"x-target", "shadow_exhausted"}};
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));
    ASSERT_EQ(calls->size(), 1);
    EXPECT_EQ((*calls)[0].overall_status, RateLimit::OverallStatus::Ok);
    EXPECT_TRUE((*calls)[0].statuses[0].shadow_over_limit);
    EXPECT_EQ(ok_before + 1, findCounter("test.http_local_rate_limit.ok"));
    EXPECT_EQ(rate_limited_before, findCounter("test.http_local_rate_limit.rate_limited"));
    EXPECT_EQ(shadow_before, findCounter("test.http_local_rate_limit.shadow_mode"));
    EXPECT_EQ(overridden_before, findCounter("test.http_local_rate_limit.over_limit_overridden"));

    Http::TestResponseHeaderMapImpl resp_headers;
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
    EXPECT_EQ("", resp_headers.get_("x-ratelimit-remaining"));
  }
}

TEST_F(RateLimitsOverrideOptionFilterTest, AllLevelsPeekAndResponseConsumerAggregation) {
  // 1) When PEEK consumer returns Default or Reject on an exhausted route, the lower CONSUME
  // filter-level bucket must NOT lose any tokens.
  for (auto decision :
       {RateLimit::ResponseDecision::Default, RateLimit::ResponseDecision::Reject}) {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory consumer_factory(
        "test.all_levels_reject_consumer", calls,
        RateLimit::ResponseConsumerResult{decision, /*clear_route_cache=*/true});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(consumer_factory);

    // Filter level is CONSUME with max_tokens=1; VH is PEEK (max_tokens=5); Route is PEEK
    // (max_tokens=1) with response_consumer.
    setUpTest({.max_tokens = 1}, {.option = AllLevels, .max_tokens = 5, .peek = true},
              {.option = AllLevels,
               .max_tokens = 1,
               .peek = true,
               .response_consumer_name = "test.all_levels_reject_consumer"});

    std::vector<RateLimit::Descriptor> drain_route{{{{"generic_key", "route-key"}}}};
    route_config_->consumeDescriptors(drain_route);

    Http::TestRequestHeaderMapImpl request_headers;
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers, false));

    // Only the 2 PEEK levels (route, then VH) were evaluated and passed to the consumer.
    ASSERT_EQ(calls->size(), 1);
    EXPECT_EQ((*calls)[0].overall_status, RateLimit::OverallStatus::OverLimit);
    ASSERT_EQ((*calls)[0].descriptors.size(), 2);
    ASSERT_EQ((*calls)[0].statuses.size(), 2);
    EXPECT_EQ((*calls)[0].statuses[0].code, RateLimit::DescriptorStatus::Code::OverLimit);
    EXPECT_EQ((*calls)[0].statuses[1].code, RateLimit::DescriptorStatus::Code::Ok);

    // Verify the filter-level CONSUME bucket still has its full 1 token!
    std::vector<RateLimit::Descriptor> filter_desc{{{{"generic_key", "filter-key"}}}};
    EXPECT_TRUE(config_->requestAllowed(filter_desc).allowed);
  }

  // 2) When PEEK consumer returns Allow, the lower CONSUME filter level runs and enforces normally.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory allow_factory(
        "test.all_levels_allow_consumer", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Allow,
                                          /*clear_route_cache=*/true});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(allow_factory);

    setUpTest({.max_tokens = 1}, {.option = AllLevels, .max_tokens = 5, .peek = true},
              {.option = AllLevels,
               .max_tokens = 1,
               .peek = true,
               .response_consumer_name = "test.all_levels_allow_consumer"});

    std::vector<RateLimit::Descriptor> drain_route{{{{"generic_key", "route-key"}}}};
    route_config_->consumeDescriptors(drain_route);

    // Request 1: PEEK OverLimit overridden to Allow -> CONSUME filter level consumes 1 -> 0 tokens
    // and allows the request + clears route cache.
    Http::TestRequestHeaderMapImpl request_headers;
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
    ASSERT_EQ(calls->size(), 1);
    ASSERT_EQ((*calls)[0].descriptors.size(), 2);
    EXPECT_EQ(1U, findCounter("test.http_local_rate_limit.over_limit_overridden"));

    // Request 2: PEEK OverLimit overridden to Allow -> CONSUME filter level now exhausted (0
    // tokens) -> rejects with 429 outside consumer's reach and skips clearRouteCache!
    EXPECT_CALL(decoder_callbacks_2_.downstream_callbacks_, clearRouteCache()).Times(0);
    EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_2_->decodeHeaders(request_headers, false));
  }

  // 3) When route PEEK is allowed and VH PEEK hits shadow_mode, evaluatePeekConfigs preserves the
  // shadow-mode rejection; when all PEEK levels allow and the lower CONSUME level hits shadow_mode,
  // decodeHeaders preserves the CONSUME shadow-mode rejection.
  {
    auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
    ConfigurableResponseConsumerFactory default_factory(
        "test.all_levels_default_consumer", calls,
        RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Default, false});
    Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(default_factory);

    // 3a) Route PEEK (ok) + VH PEEK (exhausted shadow) + Filter CONSUME (ok).
    setUpTest({.max_tokens = 2},
              {.option = AllLevels, .max_tokens = 1, .shadow_mode = true, .peek = true},
              {.option = AllLevels,
               .max_tokens = 2,
               .peek = true,
               .response_consumer_name = "test.all_levels_default_consumer"});

    std::vector<RateLimit::Descriptor> drain_vh{{{{"generic_key", "vh-key"}}}};
    vh_config_->consumeDescriptors(drain_vh);

    const uint64_t shadow_before = findCounter("test.http_local_rate_limit.shadow_mode");
    Http::TestRequestHeaderMapImpl request_headers;
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
    ASSERT_EQ(calls->size(), 1);
    EXPECT_EQ((*calls)[0].overall_status, RateLimit::OverallStatus::Ok);
    ASSERT_EQ((*calls)[0].statuses.size(), 2);
    EXPECT_EQ((*calls)[0].statuses[0].code, RateLimit::DescriptorStatus::Code::Ok);
    EXPECT_TRUE((*calls)[0].statuses[1].shadow_over_limit);
    EXPECT_EQ(shadow_before + 1, findCounter("test.http_local_rate_limit.shadow_mode"));

    // 3b) Route PEEK (ok) + VH PEEK (ok) + Filter CONSUME (exhausted shadow).
    setUpTest({.max_tokens = 1, .shadow_mode = true},
              {.option = AllLevels, .max_tokens = 2, .peek = true},
              {.option = AllLevels,
               .max_tokens = 2,
               .peek = true,
               .response_consumer_name = "test.all_levels_default_consumer"});

    std::vector<RateLimit::Descriptor> drain_filter{{{{"generic_key", "filter-key"}}}};
    config_->consumeDescriptors(drain_filter);

    const uint64_t shadow_before_consume = findCounter("test.http_local_rate_limit.shadow_mode");
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
    ASSERT_EQ(calls->size(), 2);
    EXPECT_EQ((*calls)[1].overall_status, RateLimit::OverallStatus::Ok);
    EXPECT_EQ(shadow_before_consume + 1, findCounter("test.http_local_rate_limit.shadow_mode"));
  }

  // 4) ALL_LEVELS with PEEK and NO response_consumer does not consume tokens.
  setUpTest({.option = AllLevels, .max_tokens = 1, .peek = true},
            {.option = AllLevels, .max_tokens = 1, .peek = true},
            {.option = AllLevels, .max_tokens = 1, .peek = true});
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, sendTwoRequests());

  // 5) ALL_LEVELS without response_consumer still evaluates PEEK levels before CONSUME levels,
  // so an exhausted less-specific PEEK level rejects without burning the more-specific CONSUME
  // route's token.
  {
    setUpTest({.option = AllLevels, .max_tokens = 1, .peek = true},
              {.option = AllLevels, .max_tokens = 1, .peek = false},
              {.option = AllLevels, .max_tokens = 1, .peek = false});
    std::vector<RateLimit::Descriptor> drain_filter{{{{"generic_key", "filter-key"}}}};
    config_->consumeDescriptors(drain_filter);

    Http::TestRequestHeaderMapImpl request_headers;
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers, false));

    std::vector<RateLimit::Descriptor> route_desc{{{{"generic_key", "route-key"}}}};
    EXPECT_TRUE(route_config_->requestAllowed(route_desc).allowed);
    std::vector<RateLimit::Descriptor> vh_desc{{{{"generic_key", "vh-key"}}}};
    EXPECT_TRUE(vh_config_->requestAllowed(vh_desc).allowed);
  }
}

TEST_F(DescriptorFilterTest, ClearRouteCacheRefreshesPerRouteConfigOnDestroy) {
  auto calls = std::make_shared<std::vector<RecordedConsumerCall>>();
  ConfigurableResponseConsumerFactory allow_factory(
      "test.clear_cache_refresh_consumer", calls,
      RateLimit::ResponseConsumerResult{RateLimit::ResponseDecision::Allow,
                                        /*clear_route_cache=*/true});
  Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(allow_factory);

  auto make_route_config = [&](absl::string_view key, bool with_consumer) {
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit proto_config;
    const std::string consumer_block = with_consumer ? R"EOF(
response_consumer:
  name: test.clear_cache_refresh_consumer
  typed_config:
    "@type": type.googleapis.com/google.protobuf.Struct
)EOF"
                                                     : "";
    TestUtility::loadFromYaml(fmt::format(R"EOF(
stat_prefix: test
request_mode: PEEK
enable_x_ratelimit_headers: DRAFT_VERSION_03
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
{}descriptors:
- entries:
  - key: target
    value: {}
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
rate_limits:
- actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: {}
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: {}
)EOF",
                                          consumer_block, key, key, key),
                              proto_config);
    absl::Status status = absl::OkStatus();
    auto cfg =
        std::make_shared<FilterConfig>(proto_config, factory_context_, *stats_.rootScope(), status);
    EXPECT_TRUE(status.ok()) << status;
    return cfg;
  };

  setUpTest(R"EOF(
stat_prefix: test
token_bucket:
  max_tokens: 10
  tokens_per_fill: 10
  fill_interval: 60s
)EOF");

  auto route_a = make_route_config("route_a", /*with_consumer=*/true);
  auto route_b = make_route_config("route_b", /*with_consumer=*/false);
  // Keep raw pointer alive only via shared_ptr so we can drop route_a after decodeHeaders()
  // to simulate an SRDS snapshot replacement.
  Router::RouteSpecificFilterConfigs active_configs{route_a.get()};
  ON_CALL(decoder_callbacks_, perFilterConfigs()).WillByDefault(testing::Invoke([&]() {
    return active_configs;
  }));

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache())
      .WillOnce(testing::Invoke([&]() { active_configs = {route_b.get()}; }));

  Http::TestRequestHeaderMapImpl req_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));
  // Drop the original route config after clearRouteCache() returned.
  route_a.reset();

  // encodeHeaders() must remain safe without touching the destroyed route_a config.
  Http::TestResponseHeaderMapImpl resp_headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, false));
  EXPECT_EQ("1", resp_headers.get_("x-ratelimit-remaining"));

  // onDestroy() must refresh and charge route_b's apply_on_stream_done bucket (1 -> 0).
  setStreamHeaders(&req_headers, &resp_headers);
  filter_->onDestroy();
  std::vector<RateLimit::Descriptor> desc_b{{{{"target", "route_b"}}}};
  EXPECT_FALSE(route_b->evaluateDescriptors(desc_b, nullptr).allowed);
}

TEST_F(DescriptorFilterTest, PeekLocalRejectionSkipsStreamDoneAndPreservesConsumeLevel) {
  // 1) Single-config PEEK with wildcard LRU size 1: rejecting an exhausted key must skip
  // onDestroy() so it neither deducts tokens nor allocates/evicts LRU entries.
  {
    setUpTest(R"EOF(
stat_prefix: test
request_mode: PEEK
max_dynamic_descriptors: 1
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
  - key: user
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
rate_limits:
- actions:
  - request_headers:
      header_name: x-user
      descriptor_key: user
- apply_on_stream_done: true
  actions:
  - request_headers:
      header_name: x-done
      descriptor_key: user
)EOF");
    std::vector<RateLimit::Descriptor> alice{{{{"user", "alice"}}}};
    config_->consumeDescriptors(alice);

    Http::TestRequestHeaderMapImpl req_headers{{"x-user", "alice"}, {"x-done", "bob"}};
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(req_headers, false));
    setStreamHeaders(&req_headers, nullptr);
    filter_->onDestroy();

    // If onDestroy() had inserted "bob", "alice" would have been evicted from the size-1 LRU cache
    // and would peek as a fresh 1-token bucket.
    EXPECT_FALSE(config_->evaluateDescriptors(alice, nullptr).allowed);
  }

  // 2) Mixed ALL_LEVELS stack: on a local 429, PEEK levels skip apply_on_stream_done while legacy
  // CONSUME levels still run apply_on_stream_done.
  {
    setUpTest(R"EOF(
stat_prefix: test
token_bucket:
  max_tokens: 10
  tokens_per_fill: 10
  fill_interval: 60s
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
  - key: done
    value: filter
  token_bucket:
    max_tokens: 5
    tokens_per_fill: 5
    fill_interval: 60s
rate_limits:
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_key: done
      descriptor_value: filter
)EOF");
    envoy::extensions::filters::http::local_ratelimit::v3::LocalRateLimit route_proto;
    TestUtility::loadFromYaml(R"EOF(
stat_prefix: test
request_mode: PEEK
rate_limits_override_option: ALL_LEVELS
filter_enabled:
  runtime_key: test_enabled
  default_value:
    numerator: 100
    denominator: HUNDRED
filter_enforced:
  runtime_key: test_enforced
  default_value:
    numerator: 100
    denominator: HUNDRED
descriptors:
- entries:
  - key: target
    value: route_check
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
- entries:
  - key: done
    value: route
  token_bucket:
    max_tokens: 1
    tokens_per_fill: 1
    fill_interval: 60s
rate_limits:
- actions:
  - generic_key:
      descriptor_key: target
      descriptor_value: route_check
- apply_on_stream_done: true
  actions:
  - generic_key:
      descriptor_key: done
      descriptor_value: route
)EOF",
                              route_proto);
    absl::Status status = absl::OkStatus();
    auto route_cfg =
        std::make_shared<FilterConfig>(route_proto, factory_context_, *stats_.rootScope(), status);
    ASSERT_TRUE(status.ok()) << status;
    route_cfg->consumeDescriptors({{{{"target", "route_check"}}}});

    ON_CALL(decoder_callbacks_, perFilterConfigs())
        .WillByDefault(Return(Router::RouteSpecificFilterConfigs{route_cfg.get()}));

    Http::TestRequestHeaderMapImpl req_headers;
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(req_headers, false));
    setStreamHeaders(&req_headers, nullptr);
    filter_->onDestroy();

    // PEEK route level skipped completion accounting (1 token left).
    EXPECT_TRUE(route_cfg->evaluateDescriptors({{{{"done", "route"}}}}, nullptr).allowed);
    // Legacy CONSUME filter level ran completion accounting (5 -> 4 tokens).
    auto filter_done = config_->requestAllowed({{{{"done", "filter"}}}});
    ASSERT_NE(nullptr, filter_done.token_bucket_context);
    EXPECT_EQ(3U, filter_done.token_bucket_context->remainingTokens());

    // 3) MOST_SPECIFIC_ONLY with PEEK-only stream-done rule returns early without reading headers.
    route_proto.set_rate_limits_override_option(
        envoy::extensions::common::ratelimit::v3::MOST_SPECIFIC_ONLY);
    status = absl::OkStatus();
    auto peek_only_cfg =
        std::make_shared<FilterConfig>(route_proto, factory_context_, *stats_.rootScope(), status);
    ASSERT_TRUE(status.ok()) << status;
    peek_only_cfg->consumeDescriptors({{{{"target", "route_check"}}}});
    ON_CALL(decoder_callbacks_2_, perFilterConfigs())
        .WillByDefault(Return(Router::RouteSpecificFilterConfigs{peek_only_cfg.get()}));
    EXPECT_CALL(decoder_callbacks_2_, sendLocalReply(Http::Code::TooManyRequests, _, _, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_2_->decodeHeaders(req_headers, false));
    EXPECT_CALL(decoder_callbacks_2_, requestHeaders()).Times(0);
    filter_2_->onDestroy();
    EXPECT_TRUE(peek_only_cfg->evaluateDescriptors({{{{"done", "route"}}}}, nullptr).allowed);
  }
}

} // namespace LocalRateLimitFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
