#include <string>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/integration/http_integration.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

class ExtAuthzCacheIntegrationTest : public Grpc::GrpcClientIntegrationParamTest,
                                     public HttpIntegrationTest {
public:
  ExtAuthzCacheIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, ExtAuthzCacheIntegrationTest::ipVersion()) {}

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz_cluster");
      ConfigHelper::setHttp2(*ext_authz_cluster);

      envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
      TestUtility::loadFromYaml(R"EOF(
transport_api_version: V3
cache:
  name: envoy.http.ext_authz.cache.local
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.http.ext_authz.cache.local.v3.LocalCache
    ttl: 60s
    max_entries: 100
    key_headers: ["authorization"]
)EOF",
                                proto_config);
      setGrpcService(*proto_config.mutable_grpc_service(), "ext_authz_cluster",
                     fake_upstreams_.back()->localAddress());

      envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter filter;
      filter.set_name("envoy.filters.http.ext_authz");
      std::ignore = filter.mutable_typed_config()->PackFrom(proto_config);
      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(filter));
    });
    HttpIntegrationTest::initialize();
    codec_client_ = makeHttpConnection(lookupPort("http"));
  }

  IntegrationStreamDecoderPtr sendRequest(const std::string& authorization) {
    return codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test"},
                                       {":scheme", "http"},
                                       {":authority", "host"},
                                       {"x-not-in-key", "value"},
                                       {"authorization", authorization}});
  }

  // Answers the next check request, which must only contain the key header.
  void answerCheck(const std::string& expected_authorization, bool allow) {
    if (ext_authz_connection_ == nullptr) {
      ASSERT_TRUE(
          fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, ext_authz_connection_));
    }
    ASSERT_TRUE(ext_authz_connection_->waitForNewStream(*dispatcher_, newExtAuthzRequest()));
    FakeStream* ext_authz_request = ext_authz_requests_.back().get();
    envoy::service::auth::v3::CheckRequest check_request;
    ASSERT_TRUE(ext_authz_request->waitForGrpcMessage(*dispatcher_, check_request));
    ASSERT_TRUE(ext_authz_request->waitForEndStream(*dispatcher_));

    const auto& http = check_request.attributes().request().http();
    EXPECT_EQ(http.headers().size(), 1);
    EXPECT_EQ(http.headers().at("authorization"), expected_authorization);
    EXPECT_TRUE(http.path().empty());
    EXPECT_FALSE(check_request.attributes().source().has_address());

    envoy::service::auth::v3::CheckResponse check_response;
    if (allow) {
      check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
      auto* header = check_response.mutable_ok_response()->add_headers()->mutable_header();
      header->set_key("x-user");
      header->set_value(expected_authorization);
    } else {
      check_response.mutable_status()->set_code(
          Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
      check_response.mutable_denied_response()->mutable_status()->set_code(
          envoy::type::v3::Forbidden);
      check_response.mutable_denied_response()->set_body("denied");
    }
    ext_authz_request->startGrpcStream();
    ext_authz_request->sendGrpcMessage(check_response);
    ext_authz_request->finishGrpcStream(Grpc::Status::Ok);
  }

  void expectAllowed(IntegrationStreamDecoderPtr& response, const std::string& expected_user) {
    if (fake_upstream_connection_ == nullptr) {
      ASSERT_TRUE(
          fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    }
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-user"))[0]->value(),
              expected_user);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getStatusValue(), "200");
  }

  void expectDenied(IntegrationStreamDecoderPtr& response) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getStatusValue(), "403");
    EXPECT_EQ(response->body(), "denied");
  }

  // FakeStream::encode*() posts work that uses the stream to the fake upstream thread, so the
  // streams of the authorization server are kept until its connection is closed.
  FakeStreamPtr& newExtAuthzRequest() { return ext_authz_requests_.emplace_back(); }

  void cleanup() {
    if (ext_authz_connection_ != nullptr) {
      ASSERT_TRUE(ext_authz_connection_->close());
      ASSERT_TRUE(ext_authz_connection_->waitForDisconnect());
    }
    ext_authz_requests_.clear();
    cleanupUpstreamAndDownstream();
  }

  FakeHttpConnectionPtr ext_authz_connection_;
  std::vector<FakeStreamPtr> ext_authz_requests_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, ExtAuthzCacheIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         Grpc::GrpcClientIntegrationParamTest::protocolTestParamsToString);

TEST_P(ExtAuthzCacheIntegrationTest, CachesAllowedAndDeniedDecisions) {
  initialize();

  // Misses: the authorization server decides.
  auto response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");

  response = sendRequest("Bearer mallory");
  answerCheck("Bearer mallory", false);
  expectDenied(response);

  // Hits: the cached decisions are applied without calling the authorization server.
  response = sendRequest("Bearer alice");
  expectAllowed(response, "Bearer alice");
  response = sendRequest("Bearer mallory");
  expectDenied(response);

  test_server_->waitForCounter("http.config_test.ext_authz.cache.miss", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.insert", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.hit", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.ok", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.denied", testing::Eq(2));
  // Only the decisions of the authorization server are charged to the cluster.
  test_server_->waitForCounter("cluster.cluster_0.ext_authz.ok", testing::Eq(1));

  cleanup();
}

TEST_P(ExtAuthzCacheIntegrationTest, BypassWithoutKeyHeader) {
  initialize();

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  if (ext_authz_connection_ == nullptr) {
    ASSERT_TRUE(fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, ext_authz_connection_));
  }
  ASSERT_TRUE(ext_authz_connection_->waitForNewStream(*dispatcher_, newExtAuthzRequest()));
  FakeStream* ext_authz_request = ext_authz_requests_.back().get();
  envoy::service::auth::v3::CheckRequest check_request;
  ASSERT_TRUE(ext_authz_request->waitForGrpcMessage(*dispatcher_, check_request));
  // The usual check request.
  EXPECT_EQ(check_request.attributes().request().http().path(), "/test/long/url");

  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
  check_response.mutable_denied_response()->set_body("denied");
  ext_authz_request->startGrpcStream();
  ext_authz_request->sendGrpcMessage(check_response);
  ext_authz_request->finishGrpcStream(Grpc::Status::Ok);
  expectDenied(response);

  test_server_->waitForCounter("http.config_test.ext_authz.cache.bypass", testing::Eq(1));
  EXPECT_EQ(test_server_->counter("http.config_test.ext_authz.cache.insert")->value(), 0);

  cleanup();
}

class ExtAuthzHttpCacheIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                         public HttpIntegrationTest {
public:
  ExtAuthzHttpCacheIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP1);
  }

  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz_cluster");

      envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
      TestUtility::loadFromYaml(absl::StrCat(R"EOF(
transport_api_version: V3
http_service:
  server_uri:
    uri: http://auth.example:9002
    cluster: ext_authz_cluster
    timeout: 300s
)EOF",
                                             http_service_path_yaml_, R"EOF(
  authorization_response:
    allowed_upstream_headers:
      patterns:
      - exact: x-user
cache:
  name: envoy.http.ext_authz.cache.local
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.http.ext_authz.cache.local.v3.LocalCache
    ttl: 60s
    max_entries: 100
    key_headers: ["authorization"]
)EOF",
                                             miss_request_headers_yaml_),
                                proto_config);

      envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter filter;
      filter.set_name("envoy.filters.http.ext_authz");
      std::ignore = filter.mutable_typed_config()->PackFrom(proto_config);
      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(filter));
    });
    HttpIntegrationTest::initialize();
    codec_client_ = makeHttpConnection(lookupPort("http"));
  }

  IntegrationStreamDecoderPtr sendRequest(const std::string& authorization) {
    return codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", request_path_},
                                       {":scheme", "http"},
                                       {":authority", "host"},
                                       {"authorization", authorization}});
  }

  // Answers the next authorization request, which must only carry the key header and the
  // pseudo-headers set by the cache or the filter.
  void answerCheck(const std::string& expected_authorization, bool allow) {
    if (ext_authz_connection_ == nullptr) {
      ASSERT_TRUE(
          fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, ext_authz_connection_));
    }
    ASSERT_TRUE(ext_authz_connection_->waitForNewStream(*dispatcher_, newExtAuthzRequest()));
    FakeStream* ext_authz_request = ext_authz_requests_.back().get();
    ASSERT_TRUE(ext_authz_request->waitForEndStream(*dispatcher_));

    const auto& headers = ext_authz_request->headers();
    EXPECT_EQ(headers.getMethodValue(), expected_method_);
    EXPECT_EQ(headers.getPathValue(), expected_path_);
    EXPECT_EQ(headers.getHostValue(), "auth.example:9002");
    EXPECT_EQ(headers.get(Http::LowerCaseString("authorization"))[0]->value().getStringView(),
              expected_authorization);

    if (allow) {
      ext_authz_request->encodeHeaders(
          Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-user", expected_authorization}},
          true);
    } else {
      ext_authz_request->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "403"}}, false);
      Buffer::OwnedImpl body("denied");
      ext_authz_request->encodeData(body, true);
    }
  }

  void expectAllowed(IntegrationStreamDecoderPtr& response, const std::string& expected_user) {
    if (fake_upstream_connection_ == nullptr) {
      ASSERT_TRUE(
          fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    }
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(upstream_request_->headers().get(Http::LowerCaseString("x-user"))[0]->value(),
              expected_user);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getStatusValue(), "200");
  }

  void expectDenied(IntegrationStreamDecoderPtr& response) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getStatusValue(), "403");
    EXPECT_EQ(response->body(), "denied");
  }

  // FakeStream::encode*() posts work that uses the stream to the fake upstream thread, so the
  // streams of the authorization server are kept until its connection is closed.
  FakeStreamPtr& newExtAuthzRequest() { return ext_authz_requests_.emplace_back(); }

  void cleanup() {
    if (ext_authz_connection_ != nullptr) {
      ASSERT_TRUE(ext_authz_connection_->close());
      ASSERT_TRUE(ext_authz_connection_->waitForDisconnect());
    }
    ext_authz_requests_.clear();
    cleanupUpstreamAndDownstream();
  }

  FakeHttpConnectionPtr ext_authz_connection_;
  std::vector<FakeStreamPtr> ext_authz_requests_;
  // Appended to the http_service config.
  std::string http_service_path_yaml_{"  path_prefix: /check\n"};
  // Appended to the LocalCache config.
  std::string miss_request_headers_yaml_;
  std::string expected_method_{"GET"};
  std::string expected_path_{"/check/"};
  std::string request_path_{"/test"};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ExtAuthzHttpCacheIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ExtAuthzHttpCacheIntegrationTest, CachesAllowedAndDeniedDecisions) {
  initialize();

  // Misses: the authorization server decides.
  auto response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");

  response = sendRequest("Bearer mallory");
  answerCheck("Bearer mallory", false);
  expectDenied(response);

  // Hits: the cached decisions are applied without calling the authorization server.
  response = sendRequest("Bearer alice");
  expectAllowed(response, "Bearer alice");
  response = sendRequest("Bearer mallory");
  expectDenied(response);

  test_server_->waitForCounter("http.config_test.ext_authz.cache.miss", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.insert", testing::Eq(2));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.hit", testing::Eq(2));

  cleanup();
}

// The literal miss_request_headers replace the filter's defaults, and path_prefix still applies.
TEST_P(ExtAuthzHttpCacheIntegrationTest, MissRequestHeaders) {
  miss_request_headers_yaml_ = R"EOF(
    miss_request_headers:
    - key: ":method"
      value: POST
    - key: ":path"
      value: /authz
)EOF";
  expected_method_ = "POST";
  expected_path_ = "/check/authz";
  initialize();

  auto response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");

  response = sendRequest("Bearer alice");
  expectAllowed(response, "Bearer alice");

  test_server_->waitForCounter("http.config_test.ext_authz.cache.miss", testing::Eq(1));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.hit", testing::Eq(1));

  cleanup();
}

// The query parameters of the key reach the HTTP authorization server in the path.
TEST_P(ExtAuthzHttpCacheIntegrationTest, KeyQueryParamsAreSentInPath) {
  miss_request_headers_yaml_ = R"EOF(
    key_query_params: ["tenant"]
)EOF";
  request_path_ = "/test?tenant=a%20b&other=1";
  expected_path_ = "/check/?tenant=a%20b";
  initialize();

  auto response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");

  // Parameters that are not part of the key don't matter.
  request_path_ = "/other?other=2&tenant=a%20b";
  response = sendRequest("Bearer alice");
  expectAllowed(response, "Bearer alice");

  test_server_->waitForCounter("http.config_test.ext_authz.cache.miss", testing::Eq(1));
  test_server_->waitForCounter("http.config_test.ext_authz.cache.hit", testing::Eq(1));

  cleanup();
}

// path_override replaces the whole path, so the key query parameters don't reach the HTTP
// authorization server. They are still part of the key.
TEST_P(ExtAuthzHttpCacheIntegrationTest, PathOverrideDropsKeyQueryParams) {
  http_service_path_yaml_ = "  path_override: /authz\n";
  miss_request_headers_yaml_ = R"EOF(
    key_query_params: ["tenant"]
)EOF";
  request_path_ = "/test?tenant=a";
  expected_path_ = "/authz";
  initialize();

  auto response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");

  response = sendRequest("Bearer alice");
  expectAllowed(response, "Bearer alice");
  test_server_->waitForCounter("http.config_test.ext_authz.cache.hit", testing::Eq(1));

  request_path_ = "/test?tenant=b";
  response = sendRequest("Bearer alice");
  answerCheck("Bearer alice", true);
  expectAllowed(response, "Bearer alice");
  test_server_->waitForCounter("http.config_test.ext_authz.cache.miss", testing::Eq(2));

  cleanup();
}

} // namespace
} // namespace Envoy
