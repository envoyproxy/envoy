#include <string>
#include <utility>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/filters/http/ratelimit/v3/rate_limit.pb.h"
#include "envoy/extensions/filters/http/ratelimit/v3/rate_limit.pb.validate.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/ratelimit/ratelimit.h"
#include "envoy/service/ratelimit/v3/rls.pb.h"

#include "source/common/buffer/zero_copy_input_stream_impl.h"
#include "source/common/grpc/codec.h"
#include "source/common/grpc/common.h"
#include "source/extensions/filters/http/common/ratelimit_headers.h"
#include "source/extensions/filters/http/ratelimit/config.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/extensions/filters/common/ratelimit/utils.h"
#include "test/integration/autonomous_upstream.h"
#include "test/integration/http_integration.h"
#include "test/test_common/registry.h"

#include "gtest/gtest.h"

using testing::Ge;
namespace Envoy {
namespace {

// Tests Ratelimit functionality with config in filter.
class RatelimitIntegrationTest : public Grpc::GrpcClientIntegrationParamTest,
                                 public HttpIntegrationTest {
public:
  RatelimitIntegrationTest() : HttpIntegrationTest(Http::CodecClient::Type::HTTP2, ipVersion()) {
    skip_tag_extraction_rule_check_ = false;
  }

  void createUpstreams() override {
    setUpstreamProtocol(FakeHttpConnection::Type::HTTP2);

    // Add autonomous upstream.
    auto endpoint = upstream_address_fn_(0);
    fake_upstreams_.emplace_back(new AutonomousUpstream(
        Network::Test::createRawBufferDownstreamSocketFactory(), endpoint->ip()->port(),
        endpoint->ip()->version(), upstreamConfig(), true));

    // Add ratelimit upstream.
    addFakeUpstream(FakeHttpConnection::Type::HTTP2);
  }

  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ratelimit_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ratelimit_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ratelimit_cluster->set_name("ratelimit_cluster");
      ConfigHelper::setHttp2(*ratelimit_cluster);

      // enhance rate limit filter config based on the configuration of test.
      TestUtility::loadFromYaml(base_filter_config_, proto_config_);
      proto_config_.set_failure_mode_deny(failure_mode_deny_);
      proto_config_.set_enable_x_ratelimit_headers(enable_x_ratelimit_headers_);
      proto_config_.set_disable_x_envoy_ratelimited_header(disable_x_envoy_ratelimited_header_);
      setGrpcService(*proto_config_.mutable_rate_limit_service()->mutable_grpc_service(),
                     "ratelimit_cluster", fake_upstreams_.back()->localAddress());
      if (grpc_retry_policy_.has_value()) {
        *proto_config_.mutable_rate_limit_service()
             ->mutable_grpc_service()
             ->mutable_retry_policy() = *grpc_retry_policy_;
      }
      proto_config_.mutable_rate_limit_service()->set_transport_api_version(
          envoy::config::core::v3::ApiVersion::V3);
      if (proto_config_.rate_limits().empty()) {
        auto* rate_limit = proto_config_.add_rate_limits();
        rate_limit->add_actions()->mutable_destination_cluster();
        rate_limit->set_x_ratelimit_option(per_descriptor_x_ratelimit_option_);
      }

      envoy::config::listener::v3::Filter ratelimit_filter;
      ratelimit_filter.set_name("envoy.filters.http.ratelimit");
      std::ignore = ratelimit_filter.mutable_typed_config()->PackFrom(proto_config_);
      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ratelimit_filter));
    });
    HttpIntegrationTest::initialize();
  }

  void initiateClientConnection() {
    ratelimit_requests_.resize(num_requests_);
    upstream_requests_.resize(num_requests_);
    responses_.resize(num_requests_);
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    for (int i = 0; i < num_requests_; i++) {
      Http::TestRequestHeaderMapImpl headers{
          {":method", "POST"},    {":path", "/test/long/url"}, {":scheme", "http"},
          {":authority", "host"}, {"x-lyft-user-id", "123"},   {"x-forwarded-for", "10.0.0.1"}};
      responses_[i] = codec_client_->makeRequestWithBody(headers, request_size_);
    }
  }

  void waitForRatelimitRequest() {
    envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
    expected_request_msg.set_domain("some_domain");
    auto* entry = expected_request_msg.add_descriptors()->add_entries();
    entry->set_key("destination_cluster");
    entry->set_value("cluster_0");
    waitForRatelimitRequest(expected_request_msg);
  }

  void waitForRatelimitRequest(
      const envoy::service::ratelimit::v3::RateLimitRequest& expected_request_msg) {
    if (fake_ratelimit_connection_ == nullptr) {
      AssertionResult result =
          fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_ratelimit_connection_);
      RELEASE_ASSERT(result, result.message());
    }
    for (int i = 0; i < num_requests_; i++) {
      AssertionResult result =
          fake_ratelimit_connection_->waitForNewStream(*dispatcher_, ratelimit_requests_[i]);
      RELEASE_ASSERT(result, result.message());
      envoy::service::ratelimit::v3::RateLimitRequest request_msg;
      result = ratelimit_requests_[i]->waitForGrpcMessage(*dispatcher_, request_msg);
      RELEASE_ASSERT(result, result.message());
      result = ratelimit_requests_[i]->waitForEndStream(*dispatcher_);
      RELEASE_ASSERT(result, result.message());
      EXPECT_EQ("POST", ratelimit_requests_[i]->headers().getMethodValue());
      EXPECT_EQ("/envoy.service.ratelimit.v3.RateLimitService/ShouldRateLimit",
                ratelimit_requests_[i]->headers().getPathValue());
      EXPECT_EQ("application/grpc", ratelimit_requests_[i]->headers().getContentTypeValue());

      EXPECT_EQ(expected_request_msg.DebugString(), request_msg.DebugString());
    }
  }

  void waitForSuccessfulUpstreamResponse(int request_id) {
    EXPECT_TRUE(responses_[request_id]->waitForEndStream());
    EXPECT_TRUE(responses_[request_id]->complete());
    EXPECT_EQ("200", responses_[request_id]->headers().getStatusValue());
  }

  void waitForFailedUpstreamResponse(uint32_t response_code, int request_id) {
    EXPECT_TRUE(responses_[request_id]->waitForEndStream());
    EXPECT_TRUE(responses_[request_id]->complete());
    EXPECT_EQ(std::to_string(response_code), responses_[request_id]->headers().getStatusValue());
  }

  std::string waitForUpstreamResponse(int request_id) {
    EXPECT_TRUE(responses_[request_id]->waitForEndStream());
    EXPECT_TRUE(responses_[request_id]->complete());
    return std::string(responses_[request_id]->headers().getStatusValue());
  }

  void sendRateLimitResponse(
      envoy::service::ratelimit::v3::RateLimitResponse::Code code,
      const Extensions::Filters::Common::RateLimit::DescriptorStatusList& descriptor_statuses,
      const Http::ResponseHeaderMap& response_headers_to_add,
      const Http::RequestHeaderMap& request_headers_to_add, int request_id,
      envoy::service::ratelimit::v3::QuotaMode quota_mode =
          envoy::service::ratelimit::v3::QuotaMode::DEFAULT) {
    ratelimit_requests_[request_id]->startGrpcStream();
    envoy::service::ratelimit::v3::RateLimitResponse response_msg;
    response_msg.set_overall_code(code);
    if (quota_mode != envoy::service::ratelimit::v3::QuotaMode::DEFAULT) {
      response_msg.set_quota_mode(quota_mode);
    }
    *response_msg.mutable_statuses() = {descriptor_statuses.begin(), descriptor_statuses.end()};

    response_headers_to_add.iterate(
        [&response_msg](const Http::HeaderEntry& h) -> Http::HeaderMap::Iterate {
          auto header = response_msg.mutable_response_headers_to_add()->Add();
          header->set_key(std::string(h.key().getStringView()));
          header->set_value(std::string(h.value().getStringView()));
          return Http::HeaderMap::Iterate::Continue;
        });
    request_headers_to_add.iterate(
        [&response_msg](const Http::HeaderEntry& h) -> Http::HeaderMap::Iterate {
          auto header = response_msg.mutable_request_headers_to_add()->Add();
          header->set_key(std::string(h.key().getStringView()));
          header->set_value(std::string(h.value().getStringView()));
          return Http::HeaderMap::Iterate::Continue;
        });
    ratelimit_requests_[request_id]->sendGrpcMessage(response_msg);
    ratelimit_requests_[request_id]->finishGrpcStream(Grpc::Status::Ok);
  }

  void setNumRequests(int num_requests) { num_requests_ = num_requests; }

  void cleanup() {
    if (fake_ratelimit_connection_ != nullptr) {
      AssertionResult result = fake_ratelimit_connection_->close();
      RELEASE_ASSERT(result, result.message());
      // close() only flushes: wait for the disconnect so that the fake upstream thread is not still
      // draining the write buffer, and releasing outbound frames, when the codec is destroyed.
      result = fake_ratelimit_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
    }
    cleanupUpstreamAndDownstream();
  }

  void basicFlow() {
    initiateClientConnection();
    waitForRatelimitRequest();
    sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                          Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
    waitForSuccessfulUpstreamResponse(0);
    cleanup();

    EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
    EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
    EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
  }

  FakeHttpConnectionPtr fake_ratelimit_connection_;
  std::vector<FakeStreamPtr> ratelimit_requests_;
  std::vector<FakeStreamPtr> upstream_requests_;
  std::vector<IntegrationStreamDecoderPtr> responses_;

  const uint64_t request_size_ = 1024;
  const uint64_t response_size_ = 512;
  int num_requests_{1};
  bool failure_mode_deny_ = false;
  envoy::extensions::filters::http::ratelimit::v3::RateLimit::XRateLimitHeadersRFCVersion
      enable_x_ratelimit_headers_ = envoy::extensions::filters::http::ratelimit::v3::RateLimit::OFF;
  envoy::config::route::v3::RateLimit::XRateLimitOption per_descriptor_x_ratelimit_option_ =
      envoy::config::route::v3::RateLimit::UNSPECIFIED;

  bool disable_x_envoy_ratelimited_header_ = false;
  std::optional<envoy::config::core::v3::RetryPolicy> grpc_retry_policy_;
  envoy::extensions::filters::http::ratelimit::v3::RateLimit proto_config_;
  std::string base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    response_headers_to_add:
    - header:
        key: x-global-ratelimit-service
        value: rate_limit_service
  )EOF";
};

// Test that verifies failure mode cases.
class RatelimitFailureModeIntegrationTest : public RatelimitIntegrationTest {
public:
  RatelimitFailureModeIntegrationTest() { failure_mode_deny_ = true; }
};

// Test verifies that response headers provided by filter work.
class RatelimitFilterHeadersEnabledIntegrationTest : public RatelimitIntegrationTest {
public:
  RatelimitFilterHeadersEnabledIntegrationTest() {
    enable_x_ratelimit_headers_ =
        envoy::extensions::filters::http::ratelimit::v3::RateLimit::DRAFT_VERSION_03;
  }
};

// Test verifies that disabling X-Envoy-RateLimited response header works.
class RatelimitFilterEnvoyRatelimitedHeaderDisabledIntegrationTest
    : public RatelimitIntegrationTest {
public:
  RatelimitFilterEnvoyRatelimitedHeaderDisabledIntegrationTest() {
    disable_x_envoy_ratelimited_header_ = true;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, RatelimitIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         Grpc::GrpcClientIntegrationParamTest::protocolTestParamsToString);
INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, RatelimitFailureModeIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         Grpc::GrpcClientIntegrationParamTest::protocolTestParamsToString);
INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, RatelimitFilterHeadersEnabledIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         Grpc::GrpcClientIntegrationParamTest::protocolTestParamsToString);
INSTANTIATE_TEST_SUITE_P(IpVersionsClientType,
                         RatelimitFilterEnvoyRatelimitedHeaderDisabledIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         Grpc::GrpcClientIntegrationParamTest::protocolTestParamsToString);

TEST_P(RatelimitIntegrationTest, Ok) {
  initialize();
  basicFlow();
}

TEST_P(RatelimitIntegrationTest, ShadowModeDescriptor) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();

  ratelimit_requests_[0]->startGrpcStream();
  envoy::service::ratelimit::v3::RateLimitResponse response_msg;
  response_msg.set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  auto* descriptor_status = response_msg.add_statuses();
  descriptor_status->set_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  descriptor_status->set_shadow_over_limit(true);
  ratelimit_requests_[0]->sendGrpcMessage(response_msg);
  ratelimit_requests_[0]->finishGrpcStream(Grpc::Status::Ok);

  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.shadow_over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
}

TEST_P(RatelimitIntegrationTest, OkWithHeaders) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();
  Http::TestResponseHeaderMapImpl ratelimit_response_headers{{"x-ratelimit-limit", "1000"},
                                                             {"x-ratelimit-remaining", "500"}};
  Http::TestRequestHeaderMapImpl request_headers_to_add{{"x-ratelimit-done", "true"}};

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        ratelimit_response_headers, request_headers_to_add, 0);
  waitForSuccessfulUpstreamResponse(0);

  ratelimit_response_headers.iterate(
      [response = responses_[0].get()](const Http::HeaderEntry& entry) -> Http::HeaderMap::Iterate {
        Http::LowerCaseString lower_key{std::string(entry.key().getStringView())};
        EXPECT_EQ(entry.value(), response->headers().get(lower_key)[0]->value().getStringView());
        return Http::HeaderMap::Iterate::Continue;
      });
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, OverLimit) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  EXPECT_THAT(responses_[0].get()->headers(),
              ContainsHeader(Http::Headers::get().EnvoyRateLimited,
                             Http::Headers::get().EnvoyRateLimitedValues.True));

  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, OverLimitWithHeaders) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();
  Http::TestResponseHeaderMapImpl ratelimit_response_headers{
      {"x-ratelimit-limit", "1000"}, {"x-ratelimit-remaining", "0"}, {"retry-after", "33"}};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        ratelimit_response_headers, Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  ratelimit_response_headers.iterate(
      [response = responses_[0].get()](const Http::HeaderEntry& entry) -> Http::HeaderMap::Iterate {
        Http::LowerCaseString lower_key{std::string(entry.key().getStringView())};
        EXPECT_EQ(entry.value(), response->headers().get(lower_key)[0]->value().getStringView());
        return Http::HeaderMap::Iterate::Continue;
      });

  EXPECT_THAT(responses_[0].get()->headers(),
              ContainsHeader(Http::Headers::get().EnvoyRateLimited,
                             Http::Headers::get().EnvoyRateLimitedValues.True));

  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, Error) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();
  ratelimit_requests_[0]->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "404"}}, true);
  // Rate limiter fails open
  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.error")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.failure_mode_allowed")->value());
}

TEST_P(RatelimitIntegrationTest, Timeout) {
  initialize();
  initiateClientConnection();
  waitForRatelimitRequest();
  switch (clientType()) {
  case Grpc::ClientType::EnvoyGrpc:
    test_server_->waitForCounter("cluster.ratelimit_cluster.upstream_rq_timeout", Ge(1));
    test_server_->waitForCounter("cluster.ratelimit_cluster.upstream_rq_504", Ge(1));
    EXPECT_EQ(1, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_timeout")->value());
    EXPECT_EQ(1, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_504")->value());
    break;
  case Grpc::ClientType::GoogleGrpc:
    EXPECT_EQ(1, test_server_->counter("grpc.ratelimit_cluster.streams_total")->value());
    break;
  default:
    PANIC("reached unexpected code");
  }

  // Rate limiter fails open
  waitForSuccessfulUpstreamResponse(0);

  cleanup();
}

TEST_P(RatelimitIntegrationTest, ConnectImmediateDisconnect) {
  initialize();

  initiateClientConnection();
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_ratelimit_connection_));
  ASSERT_TRUE(fake_ratelimit_connection_->close());
  ASSERT_TRUE(fake_ratelimit_connection_->waitForDisconnect());
  fake_ratelimit_connection_ = nullptr;
  // Rate limiter fails open
  waitForSuccessfulUpstreamResponse(0);
  cleanup();
}

TEST_P(RatelimitIntegrationTest, FailedConnect) {
  initialize();

  // Do not reset the fake upstream for the ratelimiter, but have it stop listening.
  // If we reset, the Envoy will continue to send H2 to the original rate limiter port, which may
  // be used by another test, and data sent to that port "unexpectedly" will cause problems for
  // that test.
  fake_upstreams_[1]->cleanUp();
  initiateClientConnection();
  // Rate limiter fails open
  waitForSuccessfulUpstreamResponse(0);
  cleanup();
}

TEST_P(RatelimitFailureModeIntegrationTest, ErrorWithFailureModeOff) {
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();
  ratelimit_requests_[0]->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);
  // Rate limiter fail closed
  waitForFailedUpstreamResponse(500, 0);
  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.error")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.failure_mode_allowed"));
}

TEST_P(RatelimitIntegrationTest, PerDescriptorXRateLimitHeadersEnabled) {
  per_descriptor_x_ratelimit_option_ = envoy::config::route::v3::RateLimit::DRAFT_VERSION_03;
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();

  Extensions::Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, descriptor_statuses,
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForSuccessfulUpstreamResponse(0);

  // We actually only have one descriptor but two statuses are returned. Only the first status
  // will be used to populate the quota policy portion of the X-RateLimit headers because the
  // second status has no corresponding descriptor and the filter level default option is OFF.
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
          "1, 1;w=60;name=\"first\""));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitRemaining,
          "2"));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitReset,
          "3"));

  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitFilterHeadersEnabledIntegrationTest, OkWithFilterHeaders) {
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();

  Extensions::Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, descriptor_statuses,
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForSuccessfulUpstreamResponse(0);

  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
          "1, 1;w=60;name=\"first\", 4;w=3600;name=\"second\""));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitRemaining,
          "2"));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitReset,
          "3"));

  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitFilterHeadersEnabledIntegrationTest, OverLimitWithFilterHeaders) {
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();

  Extensions::Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT,
                        descriptor_statuses, Http::TestResponseHeaderMapImpl{},
                        Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
          "1, 1;w=60;name=\"first\", 4;w=3600;name=\"second\""));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitRemaining,
          "2"));
  EXPECT_THAT(
      responses_[0].get()->headers(),
      ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitReset,
          "3"));

  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitFilterHeadersEnabledIntegrationTest, OkWithFilterHeadersButPerDescriptorDisabled) {
  per_descriptor_x_ratelimit_option_ = envoy::config::route::v3::RateLimit::OFF;
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();

  Extensions::Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, descriptor_statuses,
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForSuccessfulUpstreamResponse(0);

  EXPECT_THAT(
      responses_[0].get()->headers(),
      ::testing::Not(ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
          _)));

  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitFilterHeadersEnabledIntegrationTest,
       OverLimitWithFilterHeadersButPerDescriptorDisabled) {
  per_descriptor_x_ratelimit_option_ = envoy::config::route::v3::RateLimit::OFF;
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();

  Extensions::Filters::Common::RateLimit::DescriptorStatusList descriptor_statuses{
      Envoy::RateLimit::buildDescriptorStatus(
          1, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::MINUTE, "first", 2, 3),
      Envoy::RateLimit::buildDescriptorStatus(
          4, envoy::service::ratelimit::v3::RateLimitResponse::RateLimit::HOUR, "second", 5, 6)};
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT,
                        descriptor_statuses, Http::TestResponseHeaderMapImpl{},
                        Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  EXPECT_THAT(
      responses_[0].get()->headers(),
      ::testing::Not(ContainsHeader(
          Extensions::HttpFilters::Common::RateLimit::XRateLimitHeaders::get().XRateLimitLimit,
          _)));

  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitFilterEnvoyRatelimitedHeaderDisabledIntegrationTest,
       OverLimitWithoutEnvoyRatelimitedHeader) {
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  EXPECT_THAT(responses_[0].get()->headers(),
              ::testing::Not(ContainsHeader(Http::Headers::get().EnvoyRateLimited, _)));

  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, OverLimitAndOK) {
  initialize();

  const int num_requests = 4;
  setNumRequests(num_requests);

  initiateClientConnection();
  waitForRatelimitRequest();
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 1);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 2);

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 3);
  std::map<std::string, int> status_cnt;
  for (int i = 0; i < num_requests; i++) {
    status_cnt[waitForUpstreamResponse(i)]++;
  }
  EXPECT_EQ(status_cnt["200"], 2);
  EXPECT_EQ(status_cnt["429"], 2);

  cleanup();

  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, OverLimitResponseHeadersToAdd) {
  initialize();

  initiateClientConnection();
  waitForRatelimitRequest();
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForFailedUpstreamResponse(429, 0);

  EXPECT_THAT(responses_[0].get()->headers(),
              ContainsHeader(Http::Headers::get().EnvoyRateLimited,
                             Http::Headers::get().EnvoyRateLimitedValues.True));
  EXPECT_THAT(responses_[0].get()->headers(),
              ContainsHeader("x-global-ratelimit-service", "rate_limit_service"));
  cleanup();

  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, ClusterMetadata) {
  config_helper_.addClusterFilterMetadata(R"EOF(
envoy.xxx:
  test: foo
)EOF");

  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    rate_limits:
    - actions:
      - metadata:
          descriptor_key: cluster_metadata
          metadata_key:
            key: envoy.xxx
            path:
            - key: test
          source: CLUSTER_ENTRY
    - actions:
      - destination_cluster: {}
  )EOF";

  initialize();
  initiateClientConnection();

  AssertionResult result =
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_ratelimit_connection_);
  RELEASE_ASSERT(result, result.message());
  AssertionResult result2 =
      fake_ratelimit_connection_->waitForNewStream(*dispatcher_, ratelimit_requests_[0]);
  RELEASE_ASSERT(result2, result2.message());
  envoy::service::ratelimit::v3::RateLimitRequest request_msg;
  result = ratelimit_requests_[0]->waitForGrpcMessage(*dispatcher_, request_msg);
  RELEASE_ASSERT(result, result.message());
  result = ratelimit_requests_[0]->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  // Verify that descriptor created from cluster metadata is present
  auto* descriptor = expected_request_msg.add_descriptors();
  auto* entry = descriptor->add_entries();
  entry->set_key("cluster_metadata");
  entry->set_value("foo");

  descriptor = expected_request_msg.add_descriptors();
  entry = descriptor->add_entries();
  entry->set_key("destination_cluster");
  entry->set_value("cluster_0");

  EXPECT_TRUE(TestUtility::protoEqual(expected_request_msg, request_msg));

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
}

TEST_P(RatelimitIntegrationTest, ClusterLocalityEntry) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* locality = bootstrap.mutable_static_resources()
                         ->mutable_clusters(0)
                         ->mutable_load_assignment()
                         ->mutable_endpoints(0);

    const std::string metadata_yaml = R"EOF(
      filter_metadata:
        envoy.xxx:
          test: foo
    )EOF";
    TestUtility::loadFromYaml(metadata_yaml, *locality->mutable_metadata());
  });

  // Applied when the stream is complete so the host is available to get locality metadata.
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    rate_limits:
    - actions:
      - metadata:
          descriptor_key: cluster_locality_metadata
          metadata_key:
            key: envoy.xxx
            path:
            - key: test
          source: CLUSTER_LOCALITY_ENTRY
      apply_on_stream_done: true
    - actions:
      - destination_cluster: {}
  )EOF";

  initialize();
  initiateClientConnection();

  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  auto* descriptor = expected_request_msg.add_descriptors();
  auto* entry = descriptor->add_entries();
  entry->set_key("destination_cluster");
  entry->set_value("cluster_0");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  // Safe stream for the first rate limit request to prevent race condition between destroying it
  // and receiving new rate limit request.
  FakeStreamPtr first_stream = std::move(ratelimit_requests_[0]);

  // The cluster locality entry should be added to the rate limit request sent
  // on the response path.
  expected_request_msg.mutable_descriptors()->Clear();
  descriptor = expected_request_msg.add_descriptors();
  entry = descriptor->add_entries();
  entry->set_key("cluster_locality_metadata");
  entry->set_value("foo");
  waitForRatelimitRequest(expected_request_msg);

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);
  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
}

// End-to-end: a stream-done descriptor whose hits_addend is a %RESP() substitution resolves the
// value from the upstream response header. This is the response-based rate limiting path that
// previously required a dynamic-metadata hop.
TEST_P(RatelimitIntegrationTest, ResponseHeaderHitsAddendOnStreamDone) {
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
    - actions:
      - generic_key:
          descriptor_value: on-stream-done
      hits_addend:
        format: "%RESP(x-actual-cost)%"
      apply_on_stream_done: true
  )EOF";

  initialize();

  // The upstream response carries the cost header the stream-done descriptor reads via %RESP().
  reinterpret_cast<AutonomousUpstream*>(fake_upstreams_.front().get())
      ->setResponseHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
          Http::TestResponseHeaderMapImpl({{":status", "200"}, {"x-actual-cost", "7"}})));

  initiateClientConnection();

  // Request-path descriptor.
  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  // Keep the request-path stream alive to avoid a race between destroying it and receiving the
  // stream-done request.
  FakeStreamPtr first_stream = std::move(ratelimit_requests_[0]);

  // Stream-done descriptor: populated on the response path with hits_addend resolved from the
  // x-actual-cost response header.
  expected_request_msg.mutable_descriptors()->Clear();
  auto* descriptor = expected_request_msg.add_descriptors();
  entry = descriptor->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-stream-done");
  descriptor->mutable_hits_addend()->set_value(7);
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  // Only the request-path call bumps the ok counter; the stream-done call uses the detached
  // callback which does not touch filter stats.
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
}

// Backward-compat: when the response header referenced by %RESP() is absent, the stream-done
// descriptor resolves to an empty (non-numeric) value and is dropped, so no stream-done rate limit
// request is issued. Only the request-path call reaches the rate limit service.
TEST_P(RatelimitIntegrationTest, ResponseHeaderHitsAddendMissingOnStreamDone) {
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
    - actions:
      - generic_key:
          descriptor_value: on-stream-done
      hits_addend:
        format: "%RESP(x-actual-cost)%"
      apply_on_stream_done: true
  )EOF";

  initialize();
  initiateClientConnection();

  // Request-path descriptor still reaches the rate limit service.
  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  // The stream-done descriptor was dropped (no x-actual-cost header), so only the single
  // request-path rate limit request was sent over the wire. The RLS request counter is
  // client-type specific (EnvoyGrpc routes through the cluster manager; GoogleGrpc does not).
  switch (clientType()) {
  case Grpc::ClientType::EnvoyGrpc:
    EXPECT_EQ(1, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_total")->value());
    break;
  case Grpc::ClientType::GoogleGrpc:
    EXPECT_EQ(1, test_server_->counter("grpc.ratelimit_cluster.streams_total")->value());
    break;
  default:
    PANIC("reached unexpected code");
  }
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
}

TEST_P(RatelimitIntegrationTest, TwoStepCheckAndConsumeQuotaModes) {
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    request_quota_mode: CHECK
    stream_done_quota_mode: CONSUME
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
    - actions:
      - generic_key:
          descriptor_value: on-stream-done
      hits_addend:
        format: "%RESP(x-actual-cost)%"
      apply_on_stream_done: true
  )EOF";

  initialize();

  autonomous_upstream_ = true;
  reinterpret_cast<AutonomousUpstream*>(fake_upstreams_.front().get())
      ->setResponseHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
          Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-actual-cost", "7"}}));

  initiateClientConnection();

  // Request-path CHECK call.
  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CHECK);

  FakeStreamPtr first_stream = std::move(ratelimit_requests_[0]);

  // Stream-done CONSUME call with hits_addend from response header.
  expected_request_msg.mutable_descriptors()->Clear();
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CONSUME);
  auto* descriptor = expected_request_msg.add_descriptors();
  entry = descriptor->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-stream-done");
  descriptor->mutable_hits_addend()->set_value(7);
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CONSUME);

  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.error"));
}

TEST_P(RatelimitIntegrationTest, QuotaModeMismatchFailsClosed) {
  failure_mode_deny_ = true;
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    request_quota_mode: CHECK
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
  )EOF";

  initialize();
  initiateClientConnection();

  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);

  // Older RLS server leaves quota_mode unset (DEFAULT != CHECK) -> treated as server error -> 500.
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  waitForFailedUpstreamResponse(500, 0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.error")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
}

TEST_P(RatelimitIntegrationTest, QuotaModeMismatchFailsOpen) {
  failure_mode_deny_ = false;
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    request_quota_mode: CHECK
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
  )EOF";

  initialize();
  autonomous_upstream_ = true;
  initiateClientConnection();

  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);

  // Older RLS server leaves quota_mode unset (DEFAULT != CHECK) -> error, fail-open -> 200.
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0);

  waitForSuccessfulUpstreamResponse(0);
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.error")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.failure_mode_allowed")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.ok"));
}

TEST_P(RatelimitIntegrationTest, StreamDoneConsumeSkippedAfter429) {
  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 0.5s
    request_quota_mode: CHECK
    stream_done_quota_mode: CONSUME
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
    - actions:
      - generic_key:
          descriptor_value: on-stream-done
      apply_on_stream_done: true
  )EOF";

  initialize();
  initiateClientConnection();

  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("some_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("on-request");
  waitForRatelimitRequest(expected_request_msg);

  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CHECK);

  waitForFailedUpstreamResponse(429, 0);
  cleanup();

  // Only the request-path CHECK RPC was sent; stream-done CONSUME was skipped after the local 429.
  switch (clientType()) {
  case Grpc::ClientType::EnvoyGrpc:
    EXPECT_EQ(1, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_total")->value());
    break;
  case Grpc::ClientType::GoogleGrpc:
    EXPECT_EQ(1, test_server_->counter("grpc.ratelimit_cluster.streams_total")->value());
    break;
  default:
    PANIC("reached unexpected code");
  }
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit")->value());
}

namespace {

class ReroutingAllowConsumer : public RateLimit::ResponseConsumer {
public:
  RateLimit::ResponseConsumerResult consume(RateLimit::OverallStatus overall_status,
                                            absl::Span<const RateLimit::Descriptor>,
                                            absl::Span<const RateLimit::DescriptorStatus>,
                                            Http::RequestHeaderMap& request_headers,
                                            StreamInfo::StreamInfo&) const override {
    if (overall_status == RateLimit::OverallStatus::OverLimit) {
      request_headers.setCopy(Http::LowerCaseString("x-reroute"), "fallback");
      return {RateLimit::ResponseDecision::Allow, /*clear_route_cache=*/true};
    }
    return {RateLimit::ResponseDecision::Default, false};
  }
};

class ReroutingAllowConsumerFactory : public RateLimit::ResponseConsumerFactory {
public:
  std::string name() const override { return "test.integration_reroute_consumer"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  absl::StatusOr<RateLimit::ResponseConsumerPtr>
  createResponseConsumerFromProto(const Protobuf::Message&,
                                  Server::Configuration::CommonFactoryContext&) override {
    return std::make_unique<ReroutingAllowConsumer>();
  }
};

} // namespace

TEST_P(RatelimitIntegrationTest, ResponseConsumerAllowReroutesAndConsumesOnSelectedRoute) {
  ReroutingAllowConsumerFactory consumer_factory;
  Registry::InjectFactory<RateLimit::ResponseConsumerFactory> reg(consumer_factory);

  base_filter_config_ = R"EOF(
    domain: filter_domain
    timeout: 0.5s
    request_quota_mode: CHECK
    stream_done_quota_mode: CONSUME
    response_consumer:
      name: test.integration_reroute_consumer
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: filter-fallback
  )EOF";

  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* vhost = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        ASSERT_EQ(vhost->routes_size(), 1);

        // Configure per-route rate limits on the initial default route (primary).
        envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute primary_cfg;
        TestUtility::loadFromYaml(R"EOF(
          domain: primary_domain
          rate_limits:
          - actions:
            - generic_key:
                descriptor_value: primary-req
          - actions:
            - generic_key:
                descriptor_value: primary-done
            apply_on_stream_done: true
        )EOF",
                                  primary_cfg);
        ASSERT_TRUE((*vhost->mutable_routes(0)
                          ->mutable_typed_per_filter_config())["envoy.filters.http.ratelimit"]
                        .PackFrom(primary_cfg));

        // Insert a higher-priority route matched only after consumer sets x-reroute: fallback.
        envoy::config::route::v3::Route fallback_route = vhost->routes(0);
        fallback_route.mutable_typed_per_filter_config()->clear();
        auto* header_matcher = fallback_route.mutable_match()->add_headers();
        header_matcher->set_name("x-reroute");
        header_matcher->mutable_string_match()->set_exact("fallback");

        envoy::extensions::filters::http::ratelimit::v3::RateLimitPerRoute fallback_cfg;
        TestUtility::loadFromYaml(R"EOF(
          domain: fallback_domain
          rate_limits:
          - actions:
            - generic_key:
                descriptor_value: fallback-done
            apply_on_stream_done: true
        )EOF",
                                  fallback_cfg);
        ASSERT_TRUE(
            (*fallback_route.mutable_typed_per_filter_config())["envoy.filters.http.ratelimit"]
                .PackFrom(fallback_cfg));

        // Move fallback route ahead of the catch-all primary route.
        envoy::config::route::v3::Route primary_route = vhost->routes(0);
        vhost->clear_routes();
        *vhost->add_routes() = fallback_route;
        *vhost->add_routes() = primary_route;
      });

  initialize();
  autonomous_upstream_ = true;
  initiateClientConnection();

  // 1) Request-path CHECK uses primary_domain / primary-req; RLS responds OVER_LIMIT.
  envoy::service::ratelimit::v3::RateLimitRequest expected_request_msg;
  expected_request_msg.set_domain("primary_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("primary-req");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT, {},
                        Http::TestResponseHeaderMapImpl{{"x-rls-overlimit", "1"}},
                        Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CHECK);

  FakeStreamPtr first_stream = std::move(ratelimit_requests_[0]);

  // 2) Consumer overrides OverLimit -> Allow + sets x-reroute: fallback + clears route cache.
  // Stream-done CONSUME uses the re-selected fallback_domain / fallback-done!
  expected_request_msg.set_domain("fallback_domain");
  expected_request_msg.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CONSUME);
  expected_request_msg.mutable_descriptors()->Clear();
  entry = expected_request_msg.add_descriptors()->add_entries();
  entry->set_key("generic_key");
  entry->set_value("fallback-done");
  waitForRatelimitRequest(expected_request_msg);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CONSUME);

  waitForSuccessfulUpstreamResponse(0);
  EXPECT_TRUE(responses_[0]->headers().get(Http::LowerCaseString("x-envoy-ratelimited")).empty());
  EXPECT_TRUE(responses_[0]->headers().get(Http::LowerCaseString("x-rls-overlimit")).empty());
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.over_limit_overridden")->value());
  EXPECT_EQ(nullptr, test_server_->counter("cluster.cluster_0.ratelimit.over_limit"));
}

TEST_P(RatelimitIntegrationTest, ConsumeDoesNotRetryWhenGrpcServiceHasRetryPolicy) {
  if (clientType() != Grpc::ClientType::EnvoyGrpc) {
    return;
  }

  envoy::config::core::v3::RetryPolicy retry_policy;
  retry_policy.set_retry_on("reset");
  retry_policy.mutable_num_retries()->set_value(2);
  retry_policy.mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);
  grpc_retry_policy_ = retry_policy;

  base_filter_config_ = R"EOF(
    domain: some_domain
    timeout: 5s
    request_quota_mode: CHECK
    stream_done_quota_mode: CONSUME
    rate_limits:
    - actions:
      - generic_key:
          descriptor_value: on-request
    - actions:
      - generic_key:
          descriptor_value: on-stream-done
      apply_on_stream_done: true
  )EOF";

  initialize();
  autonomous_upstream_ = true;
  initiateClientConnection();

  // 1) CHECK inherits GrpcService.retry_policy: resetting the first attempt triggers a retry.
  envoy::service::ratelimit::v3::RateLimitRequest expected_check;
  expected_check.set_domain("some_domain");
  expected_check.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CHECK);
  auto* check_entry = expected_check.add_descriptors()->add_entries();
  check_entry->set_key("generic_key");
  check_entry->set_value("on-request");
  waitForRatelimitRequest(expected_check);
  ratelimit_requests_[0]->encodeResetStream();
  FakeStreamPtr reset_check_stream = std::move(ratelimit_requests_[0]);

  waitForRatelimitRequest(expected_check);
  sendRateLimitResponse(envoy::service::ratelimit::v3::RateLimitResponse::OK, {},
                        Http::TestResponseHeaderMapImpl{}, Http::TestRequestHeaderMapImpl{}, 0,
                        envoy::service::ratelimit::v3::QuotaMode::CHECK);
  FakeStreamPtr ok_check_stream = std::move(ratelimit_requests_[0]);

  waitForSuccessfulUpstreamResponse(0);

  // 2) CONSUME explicitly disables retries: resetting the CONSUME stream records stream_done_error
  // without replaying the deduction.
  envoy::service::ratelimit::v3::RateLimitRequest expected_consume;
  expected_consume.set_domain("some_domain");
  expected_consume.set_quota_mode(envoy::service::ratelimit::v3::QuotaMode::CONSUME);
  auto* consume_entry = expected_consume.add_descriptors()->add_entries();
  consume_entry->set_key("generic_key");
  consume_entry->set_value("on-stream-done");
  waitForRatelimitRequest(expected_consume);
  ratelimit_requests_[0]->encodeResetStream();

  test_server_->waitForCounter("cluster.cluster_0.ratelimit.stream_done_error", testing::Eq(1U));
  cleanup();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.ok")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ratelimit.stream_done_error")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_retry")->value());
  EXPECT_EQ(3, test_server_->counter("cluster.ratelimit_cluster.upstream_rq_total")->value());
}

} // namespace
} // namespace Envoy
