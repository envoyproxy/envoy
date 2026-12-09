#include "envoy/extensions/access_loggers/file/v3/file.pb.h"

#include "source/common/protobuf/protobuf.h"

#include "test/integration/http_integration.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using testing::ContainsRegex;
using testing::HasSubstr;

namespace Envoy {

class AccessLogIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                 public HttpIntegrationTest {
public:
  AccessLogIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(IpVersions, AccessLogIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Test COALESCE formatter returning the first available value.
TEST_P(AccessLogIntegrationTest, CoalesceFormatterFirstValueAvailable) {
  // The default :authority header is "sni.lyft.com".
  useAccessLog(
      R"(host=%COALESCE({"operators": [{"command": "REQ", "param": ":authority"}, {"command": "REQ", "param": "host"}]})%)");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  // The :authority header (sni.lyft.com) should be logged since it's the first available value.
  EXPECT_THAT(log, HasSubstr("host=sni.lyft.com"));
}

// The LISTENER_NAME formatter logs the name of the listener that accepted the connection.
TEST_P(AccessLogIntegrationTest, ListenerName) {
  useAccessLog("LISTENER_NAME=%LISTENER_NAME%");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  // The default HttpIntegrationTest listener is named "http".
  EXPECT_THAT(log, HasSubstr("LISTENER_NAME=http"));
}

// The route resolution formatters report the per stream route resolution count and time.
TEST_P(AccessLogIntegrationTest, RouteResolutionFormatters) {
  useAccessLog("RESOLUTIONS=%ROUTE_RESOLUTION_COUNT%;TIME=%ROUTE_RESOLUTION_TIME_US%");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  // The request resolves its route once, so the count is 1 and the time is a numeric microsecond
  // value rather than the unset "-".
  EXPECT_THAT(log, HasSubstr("RESOLUTIONS=1"));
  EXPECT_THAT(log, ContainsRegex("TIME=[0-9]+"));
}

// Test COALESCE formatter with fallback when first operator returns null.
TEST_P(AccessLogIntegrationTest, CoalesceFormatterFallback) {
  // Use a header that won't be present as first operator, fallback to :authority.
  useAccessLog(
      R"(host=%COALESCE({"operators": [{"command": "REQ", "param": "x-custom-host"}, {"command": "REQ", "param": ":authority"}]})%)");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  // x-custom-host is not present, so should fallback to :authority (sni.lyft.com).
  EXPECT_THAT(log, HasSubstr("host=sni.lyft.com"));
}

// Test COALESCE formatter combined with other formatters in the same log line.
TEST_P(AccessLogIntegrationTest, CoalesceFormatterWithOtherFormatters) {
  useAccessLog(
      R"(method=%REQ(:METHOD)% host=%COALESCE({"operators": [{"command": "REQ", "param": ":authority"}]})% protocol=%PROTOCOL%)");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, HasSubstr("method=GET"));
  EXPECT_THAT(log, HasSubstr("host=sni.lyft.com"));
  EXPECT_THAT(log, HasSubstr("protocol=HTTP/1.1"));
}

// Test COALESCE formatter with max_length truncation.
TEST_P(AccessLogIntegrationTest, CoalesceFormatterMaxLength) {
  // The default :authority header is "sni.lyft.com", truncated to 3 chars should be "sni".
  useAccessLog(R"(host=%COALESCE({"operators": [{"command": "REQ", "param": ":authority"}]}):3%)");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  // :authority is "sni.lyft.com", truncated to 3 chars should be "sni".
  EXPECT_THAT(log, HasSubstr("host=sni"));
}

TEST_P(AccessLogIntegrationTest, DownstreamDisconnectBeforeHeadersResponseCode) {
  useAccessLog("RESPONSE_CODE=%RESPONSE_CODE%;CEL_METHOD=%CEL(request.headers[':method'])%");
  testRouterDownstreamDisconnectBeforeRequestComplete();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, HasSubstr("RESPONSE_CODE=0;CEL_METHOD=GET"));
}

TEST_P(AccessLogIntegrationTest, DownstreamDetectedCloseType) {
  useAccessLog("CLOSE_TYPE=%DOWNSTREAM_DETECTED_CLOSE_TYPE%");
  testRouterDownstreamDisconnectBeforeRequestComplete();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, HasSubstr("CLOSE_TYPE=Normal"));
}

// COMMON_DURATION populates the downstream connection time points for HTTP. When the connection
// closes with an active stream, DS_CX_END is recorded so the connection duration renders as a
// number instead of "-".
TEST_P(AccessLogIntegrationTest, CommonDurationDownstreamConnectionActiveAtClose) {
  useAccessLog("cx=%COMMON_DURATION(DS_CX_BEG:DS_CX_END:us)%");
  testRouterDownstreamDisconnectBeforeRequestComplete();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, ContainsRegex("cx=[0-9]+"));
}

TEST_P(AccessLogIntegrationTest, WorkerId) {
  useAccessLog("WORKER_ID=%WORKER_ID%");
  testRouterDownstreamDisconnectBeforeRequestComplete();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, HasSubstr("WORKER_ID=0"));
}

TEST_P(AccessLogIntegrationTest, WorkerIdOnMultipleWorkers) {
  concurrency_ = 2;
  useAccessLog("WORKER_ID=%WORKER_ID%");

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_connection_balance_config()
        ->mutable_exact_balance();
  });

  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_route_config()
            ->mutable_virtual_hosts(0)
            ->mutable_routes(0)
            ->mutable_direct_response()
            ->set_status(200);
      });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  // Keep connection 1 open so exact balancing sends connection 2
  // to the other worker.
  auto client2 = makeHttpConnection(lookupPort("http"));
  auto response2 = client2->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  client2->close();
  codec_client_->close();

  const auto entries = waitForAccessLogEntries(access_log_name_, nullptr, 2);
  EXPECT_THAT(entries, testing::UnorderedElementsAre("WORKER_ID=0", "WORKER_ID=1"));
}

// COMMON_DURATION DS_CX_BEG is populated for completed HTTP requests, while DS_CX_END renders as
// "-" until the downstream connection closes.
TEST_P(AccessLogIntegrationTest, CommonDurationDownstreamConnectionCompletedRequest) {
  useAccessLog("rq=%COMMON_DURATION(DS_CX_BEG:DS_RX_END:us)% "
               "cx=%COMMON_DURATION(DS_CX_BEG:DS_CX_END:us)%");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, ContainsRegex("rq=[0-9]+"));
  EXPECT_THAT(log, HasSubstr("cx=-"));
}

TEST_P(AccessLogIntegrationTest, ShouldReplaceInvalidUtf8) {
  // Add incomplete UTF-8 strings.
  default_request_headers_.setForwardedFor("\xec");

  // Update access logs to use json format sorted.
  access_log_name_ = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  config_helper_.addConfigModifier(
      [this](
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        envoy::extensions::access_loggers::file::v3::FileAccessLog access_log_config;
        auto* access_log_config_to_clobber = hcm.add_access_log();
        access_log_config.set_path(access_log_name_);

        auto* log_format = access_log_config.mutable_log_format();
        auto* json = log_format->mutable_json_format();
        Envoy::Protobuf::Value v;
        v.set_string_value("%REQ(X-FORWARDED-FOR)%");
        auto fields = json->mutable_fields();
        (*fields)["x_forwarded_for"] = v;
        std::ignore =
            access_log_config_to_clobber->mutable_typed_config()->PackFrom(access_log_config);
      });
  testRouterDownstreamDisconnectBeforeRequestComplete();
  const std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, HasSubstr("x_forwarded_for\":\"\\u00ec"));
}
} // namespace Envoy
