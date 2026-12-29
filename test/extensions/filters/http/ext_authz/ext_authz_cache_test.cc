#include <map>
#include <memory>
#include <string>

#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/registry/registry.h"

#include "source/extensions/filters/http/ext_authz/auth_cache.h"
#include "source/extensions/filters/http/ext_authz/ext_authz.h"

#include "test/extensions/filters/http/ext_authz/http_filter_test_base.h"
#include "test/mocks/grpc/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace {

using Filters::Common::ExtAuthz::CheckStatus;
using Filters::Common::ExtAuthz::Response;
using testing::_;
using testing::ByMove;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

class MockAuthCacheSession : public AuthCacheSession {
public:
  MOCK_METHOD(LookupResult, lookup,
              (const RequestAttributes&, const FilterConfig&, Http::StreamDecoderFilterCallbacks&),
              (override));
  MOCK_METHOD(void, insert, (ResponseConstSharedPtr, const Http::ResponseHeaderMap*), (override));
};

class MockAuthCache : public AuthCache {
public:
  MOCK_METHOD(AuthCacheSessionPtr, createSession, (), (override));
};

class TestAuthCacheFactory : public AuthCacheFactory {
public:
  absl::StatusOr<AuthCacheSharedPtr>
  createAuthCache(const Protobuf::Message&, const std::string& stats_prefix, Stats::Scope&,
                  Server::Configuration::ServerFactoryContext&) override {
    stats_prefix_ = stats_prefix;
    if (!status_.ok()) {
      return status_;
    }
    return cache_;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }

  std::string name() const override { return "envoy.http.ext_authz.cache.test"; }

  std::shared_ptr<StrictMock<MockAuthCache>> cache_ = std::make_shared<StrictMock<MockAuthCache>>();
  absl::Status status_ = absl::OkStatus();
  std::string stats_prefix_;
};

constexpr char CacheConfig[] = R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
cache:
  name: envoy.http.ext_authz.cache.test
  typed_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
)EOF";

ResponseConstSharedPtr makeResponse(CheckStatus status) {
  auto response = std::make_shared<Response>();
  response->status = status;
  return response;
}

class HttpFilterCacheTest : public HttpFilterTestBase<testing::Test> {
public:
  void initializeWithCache(const std::string& extra_yaml = "") {
    initialize(absl::StrCat(CacheConfig, extra_yaml));
    prepareCheck();
    request_headers_ = {{":method", "GET"}, {":path", "/foo"}, {":authority", "example.com"}};
  }

  // Makes the next session of the cache return the given lookup outcome.
  MockAuthCacheSession& expectSession(ResponseConstSharedPtr cached_response, bool miss = false) {
    auto session = std::make_unique<StrictMock<MockAuthCacheSession>>();
    MockAuthCacheSession& session_ref = *session;
    EXPECT_CALL(*factory_.cache_, createSession()).WillOnce(Return(ByMove(std::move(session))));
    EXPECT_CALL(session_ref, lookup(_, _, _))
        .WillOnce([cached_response, miss](const RequestAttributes& attributes, const FilterConfig&,
                                          Http::StreamDecoderFilterCallbacks&) {
          EXPECT_EQ(attributes.headers.getPathValue(), "/foo");
          LookupResult result;
          result.cached_response = cached_response;
          if (miss) {
            result.request_to_send = std::make_unique<envoy::service::auth::v3::CheckRequest>();
            result.request_to_send->mutable_attributes()
                ->mutable_request()
                ->mutable_http()
                ->set_path("/built-by-cache");
          }
          return result;
        });
    return session_ref;
  }

  // Expects a check request and keeps its callbacks in request_callbacks_.
  void expectCheck(const std::string& expected_path) {
    EXPECT_CALL(*client_, check(_, _, _, _))
        .WillOnce([this, expected_path](Filters::Common::ExtAuthz::RequestCallbacks& callbacks,
                                        const envoy::service::auth::v3::CheckRequest& request,
                                        Tracing::Span&, const StreamInfo::StreamInfo&) {
          EXPECT_EQ(request.attributes().request().http().path(), expected_path);
          request_callbacks_ = &callbacks;
        });
  }

  uint64_t clusterCounter(const std::string& name) {
    return decoder_filter_callbacks_.clusterInfo()->statsScope().counterFromString(name).value();
  }

  TestAuthCacheFactory factory_;
  Registry::InjectFactory<AuthCacheFactory> registered_factory_{factory_};
};

TEST_F(HttpFilterCacheTest, StatsPrefix) {
  initializeWithCache();
  EXPECT_EQ(factory_.stats_prefix_, "ext_authz_prefixext_authz.cache.");
  initializeWithCache("stat_prefix: foo\n");
  EXPECT_EQ(factory_.stats_prefix_, "ext_authz_prefixext_authz.foo.cache.");
}

TEST_F(HttpFilterCacheTest, CreationError) {
  factory_.status_ = absl::InvalidArgumentError("bad cache");
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
  TestUtility::loadFromYaml(CacheConfig, proto_config);
  absl::Status creation_status = absl::OkStatus();
  FilterConfig config(proto_config, *stats_store_.rootScope(), *stats_store_.rootScope(), "",
                      factory_context_, creation_status);
  EXPECT_EQ(creation_status, absl::InvalidArgumentError("bad cache"));
}

TEST_F(HttpFilterCacheTest, HitAllowed) {
  initializeWithCache();
  auto cached = std::make_shared<Response>();
  cached->status = CheckStatus::OK;
  cached->headers_to_set = {{"x-user", "alice"}};
  expectSession(cached);
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding()).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, true));
  EXPECT_EQ(request_headers_.get_("x-user"), "alice");
  EXPECT_EQ(config_->stats().ok_.value(), 1);
  EXPECT_EQ(clusterCounter("ext_authz.ok"), 0);
  // The cached response is copied, not consumed.
  EXPECT_EQ(cached->headers_to_set.size(), 1);
}

TEST_F(HttpFilterCacheTest, HitDenied) {
  initializeWithCache();
  auto cached = std::make_shared<Response>();
  cached->status = CheckStatus::Denied;
  cached->status_code = Http::Code::Forbidden;
  cached->body = "denied";
  cached->headers_to_set = {{"x-reason", "cached"}};
  expectSession(cached);
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, false))
      .WillOnce([](const Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ(headers.getStatusValue(), "403");
        EXPECT_EQ(headers.get(Http::LowerCaseString("x-reason"))[0]->value(), "cached");
      });
  EXPECT_CALL(decoder_filter_callbacks_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ(data.toString(), "denied"); });

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers_, true));
  EXPECT_EQ(config_->stats().denied_.value(), 1);
  EXPECT_EQ(clusterCounter("ext_authz.denied"), 0);
}

TEST_F(HttpFilterCacheTest, HitDeniedInShadowMode) {
  initializeWithCache("shadow_mode: true\n");
  expectSession(makeResponse(CheckStatus::Denied));
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, true));
  EXPECT_EQ(config_->stats().shadow_denied_.value(), 1);
}

TEST_F(HttpFilterCacheTest, StoredDeniedBodyIsTruncated) {
  initializeWithCache("max_denied_response_body_bytes: 3\n");
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  filter_->decodeHeaders(request_headers_, true);

  auto response = std::make_unique<Response>(*makeResponse(CheckStatus::Denied));
  response->body = "abcdef";
  EXPECT_CALL(session, insert(_, _))
      .WillOnce([](ResponseConstSharedPtr inserted, const Http::ResponseHeaderMap*) {
        EXPECT_EQ(inserted->body, "abc");
      });
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, false));
  EXPECT_CALL(decoder_filter_callbacks_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ(data.toString(), "abc"); });
  request_callbacks_->onComplete(std::move(response));
}

TEST_F(HttpFilterCacheTest, MissInsertsAllowedDecision) {
  initializeWithCache();
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers_, true));

  auto response = std::make_unique<Response>();
  response->status = CheckStatus::OK;
  response->headers_to_set = {{"x-user", "alice"}};
  response->headers_to_remove = {"x-remove"};
  response->authz_response_headers = std::make_shared<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"cache-control", "max-age=30"}});
  EXPECT_CALL(session, insert(_, _))
      .WillOnce([](ResponseConstSharedPtr inserted,
                   const Http::ResponseHeaderMap* authz_response_headers) {
        ASSERT_NE(inserted, nullptr);
        EXPECT_EQ(inserted->status, CheckStatus::OK);
        // The headers of the authorization server response are passed apart, not stored in the
        // decision.
        EXPECT_EQ(inserted->authz_response_headers, nullptr);
        ASSERT_NE(authz_response_headers, nullptr);
        EXPECT_EQ(authz_response_headers->get(Http::LowerCaseString("cache-control"))[0]->value(),
                  "max-age=30");
        // The decision as the authorization server returned it.
        ASSERT_EQ(inserted->headers_to_set.size(), 1);
        EXPECT_EQ(inserted->headers_to_set[0].first, "x-user");
        ASSERT_EQ(inserted->headers_to_remove.size(), 1);
      });
  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding());
  request_callbacks_->onComplete(std::move(response));
  EXPECT_EQ(request_headers_.get_("x-user"), "alice");
  EXPECT_EQ(clusterCounter("ext_authz.ok"), 1);
}

TEST_F(HttpFilterCacheTest, MissInsertsDeniedDecision) {
  initializeWithCache();
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  filter_->decodeHeaders(request_headers_, true);

  EXPECT_CALL(session, insert(_, _))
      .WillOnce([](ResponseConstSharedPtr inserted, const Http::ResponseHeaderMap*) {
        EXPECT_EQ(inserted->status, CheckStatus::Denied);
      });
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, true));
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::Denied)));
}

TEST_F(HttpFilterCacheTest, MissInsertsDeniedDecisionInShadowMode) {
  initializeWithCache("shadow_mode: true\n");
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  filter_->decodeHeaders(request_headers_, true);

  EXPECT_CALL(session, insert(_, _))
      .WillOnce([](ResponseConstSharedPtr inserted, const Http::ResponseHeaderMap*) {
        EXPECT_EQ(inserted->status, CheckStatus::Denied);
      });
  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding());
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::Denied)));
}

TEST_F(HttpFilterCacheTest, MissDoesNotInsertError) {
  initializeWithCache();
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  filter_->decodeHeaders(request_headers_, true);

  EXPECT_CALL(session, insert(_, _)).Times(0);
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::Error)));
}

TEST_F(HttpFilterCacheTest, MissDoesNotInsertRejectedResponse) {
  initializeWithCache("validate_mutations: true\n");
  MockAuthCacheSession& session = expectSession(nullptr, true);
  expectCheck("/built-by-cache");
  filter_->decodeHeaders(request_headers_, true);

  auto response = std::make_unique<Response>();
  response->status = CheckStatus::OK;
  response->headers_to_set = {{"invalid-\nkey", "value"}};
  EXPECT_CALL(session, insert(_, _)).Times(0);
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, true))
      .WillOnce([](const Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ(headers.getStatusValue(), "500");
      });
  request_callbacks_->onComplete(std::move(response));
}

TEST_F(HttpFilterCacheTest, BypassSendsTheUsualRequest) {
  initializeWithCache();
  // The filter drops the session of a bypass, and the strict mock fails on any insert() call.
  expectSession(nullptr);
  expectCheck("/foo");
  filter_->decodeHeaders(request_headers_, true);

  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding());
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::OK)));
}

TEST_F(HttpFilterCacheTest, PerRouteServiceOverrideBypassesCache) {
  initializeWithCache();
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_proto;
  per_route_proto.mutable_check_settings()
      ->mutable_grpc_service()
      ->mutable_envoy_grpc()
      ->set_cluster_name("per_route_cluster");
  FilterConfigPerRoute per_route = makePerRoute(per_route_proto);
  Router::RouteSpecificFilterConfigs per_route_configs{&per_route};
  ON_CALL(decoder_filter_callbacks_, perFilterConfigs()).WillByDefault(Return(per_route_configs));

  EXPECT_CALL(*factory_.cache_, createSession()).Times(0);
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);

  // The per-route client allows the request.
  auto grpc_client_manager = std::make_shared<NiceMock<Grpc::MockAsyncClientManager>>();
  ON_CALL(factory_context_, clusterManager()).WillByDefault(ReturnRef(cm_));
  ON_CALL(cm_, grpcAsyncClientManager()).WillByDefault(ReturnRef(*grpc_client_manager));
  auto raw_grpc_client = std::make_shared<NiceMock<Grpc::MockAsyncClient>>();
  EXPECT_CALL(*grpc_client_manager, getOrCreateRawAsyncClientWithHashKey(_, _, true))
      .WillOnce(Return(absl::StatusOr<Grpc::RawAsyncClientSharedPtr>(raw_grpc_client)));
  EXPECT_CALL(*raw_grpc_client, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&& request,
                   Grpc::RawAsyncRequestCallbacks& callbacks, Tracing::Span& parent_span,
                   const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
        envoy::service::auth::v3::CheckRequest check_request;
        EXPECT_TRUE(check_request.ParseFromString(request->toString()));
        EXPECT_EQ(check_request.attributes().request().http().path(), "/foo");
        envoy::service::auth::v3::CheckResponse check_response;
        check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
        check_response.mutable_ok_response();
        std::string serialized_response;
        std::ignore = check_response.SerializeToString(&serialized_response);
        callbacks.onSuccessRaw(std::make_unique<Buffer::OwnedImpl>(serialized_response),
                               parent_span);
        return nullptr;
      });

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, true));
}

TEST_F(HttpFilterCacheTest, PerRouteHttpServiceOverrideBypassesCache) {
  initializeWithCache();
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_proto;
  auto* server_uri =
      per_route_proto.mutable_check_settings()->mutable_http_service()->mutable_server_uri();
  server_uri->set_uri("http://per-route.example/check");
  server_uri->set_cluster("per_route_cluster");
  FilterConfigPerRoute per_route = makePerRoute(per_route_proto);
  Router::RouteSpecificFilterConfigs per_route_configs{&per_route};
  ON_CALL(decoder_filter_callbacks_, perFilterConfigs()).WillByDefault(Return(per_route_configs));

  EXPECT_CALL(*factory_.cache_, createSession()).Times(0);
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);

  // The per-route HTTP client is used; its cluster does not exist, so the check fails.
  ON_CALL(factory_context_, clusterManager()).WillByDefault(ReturnRef(cm_));
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("per_route_cluster")))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(decoder_filter_callbacks_, encodeHeaders_(_, true))
      .WillOnce([](const Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ(headers.getStatusValue(), "403");
      });

  filter_->decodeHeaders(request_headers_, true);
}

TEST_F(HttpFilterCacheTest, FailedPerRouteClientBypassesCache) {
  initializeWithCache();
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_proto;
  per_route_proto.mutable_check_settings()
      ->mutable_grpc_service()
      ->mutable_envoy_grpc()
      ->set_cluster_name("per_route_cluster");
  FilterConfigPerRoute per_route = makePerRoute(per_route_proto);
  Router::RouteSpecificFilterConfigs per_route_configs{&per_route};
  ON_CALL(decoder_filter_callbacks_, perFilterConfigs()).WillByDefault(Return(per_route_configs));

  auto grpc_client_manager = std::make_shared<NiceMock<Grpc::MockAsyncClientManager>>();
  ON_CALL(factory_context_, clusterManager()).WillByDefault(ReturnRef(cm_));
  ON_CALL(cm_, grpcAsyncClientManager()).WillByDefault(ReturnRef(*grpc_client_manager));
  EXPECT_CALL(*grpc_client_manager, getOrCreateRawAsyncClientWithHashKey(_, _, true))
      .WillOnce(Return(
          absl::StatusOr<Grpc::RawAsyncClientSharedPtr>(absl::InvalidArgumentError("no cluster"))));

  // The default client sends the usual request, and the cache is not used: the route asked for
  // another authorization server.
  EXPECT_CALL(*factory_.cache_, createSession()).Times(0);
  expectCheck("/foo");
  filter_->decodeHeaders(request_headers_, true);

  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding());
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::OK)));
}

TEST_F(HttpFilterCacheTest, PerRouteContextExtensionsReachLookup) {
  initializeWithCache();
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_proto;
  (*per_route_proto.mutable_check_settings()->mutable_context_extensions())["tenant"] = "a";
  FilterConfigPerRoute per_route = makePerRoute(per_route_proto);
  Router::RouteSpecificFilterConfigs per_route_configs{&per_route};
  ON_CALL(decoder_filter_callbacks_, perFilterConfigs()).WillByDefault(Return(per_route_configs));

  auto session = std::make_unique<StrictMock<MockAuthCacheSession>>();
  EXPECT_CALL(*session, lookup(_, _, _))
      .WillOnce([](const RequestAttributes& attributes, const FilterConfig&,
                   Http::StreamDecoderFilterCallbacks&) {
        EXPECT_EQ(attributes.context_extensions.size(), 1);
        EXPECT_EQ(attributes.context_extensions.at("tenant"), "a");
        LookupResult result;
        result.cached_response = makeResponse(CheckStatus::OK);
        return result;
      });
  EXPECT_CALL(*factory_.cache_, createSession()).WillOnce(Return(ByMove(std::move(session))));
  EXPECT_CALL(*client_, check(_, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, true));
}

TEST_F(HttpFilterCacheTest, PerRouteWithRequestBodyBypassesCache) {
  initializeWithCache();
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_proto;
  per_route_proto.mutable_check_settings()->mutable_with_request_body()->set_max_request_bytes(10);
  FilterConfigPerRoute per_route = makePerRoute(per_route_proto);
  Router::RouteSpecificFilterConfigs per_route_configs{&per_route};
  ON_CALL(decoder_filter_callbacks_, perFilterConfigs()).WillByDefault(Return(per_route_configs));
  ON_CALL(*decoder_filter_callbacks_.route_, mostSpecificPerFilterConfig(_))
      .WillByDefault(Return(&per_route));

  EXPECT_CALL(*factory_.cache_, createSession()).Times(0);
  expectCheck("/foo");
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  Buffer::OwnedImpl data("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(data, true));

  EXPECT_CALL(decoder_filter_callbacks_, continueDecoding());
  request_callbacks_->onComplete(std::make_unique<Response>(*makeResponse(CheckStatus::OK)));
}

TEST_F(HttpFilterCacheTest, RejectsWithRequestBody) {
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
  TestUtility::loadFromYaml(absl::StrCat(CacheConfig, R"EOF(
with_request_body:
  max_request_bytes: 10
)EOF"),
                            proto_config);
  absl::Status creation_status = absl::OkStatus();
  FilterConfig config(proto_config, *stats_store_.rootScope(), *stats_store_.rootScope(), "",
                      factory_context_, creation_status);
  EXPECT_THAT(creation_status,
              StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                       testing::HasSubstr("can't be used with with_request_body")));
}

TEST_F(HttpFilterCacheTest, RejectsUnregisteredCacheType) {
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
  TestUtility::loadFromYaml(R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
cache:
  name: unknown
  typed_config:
    "@type": type.googleapis.com/google.protobuf.UInt32Value
)EOF",
                            proto_config);
  absl::Status creation_status = absl::OkStatus();
  FilterConfig config(proto_config, *stats_store_.rootScope(), *stats_store_.rootScope(), "",
                      factory_context_, creation_status);
  EXPECT_THAT(creation_status,
              StatusHelpers::HasStatus(
                  absl::StatusCode::kInvalidArgument,
                  testing::HasSubstr("didn't find a registered cache implementation")));
}

constexpr char HttpServiceCacheConfig[] = R"EOF(
http_service:
  server_uri:
    uri: http://auth.example:9002/check
    cluster: ext_authz_server
    timeout: 0.25s
  path_prefix: /prefix
cache:
  name: envoy.http.ext_authz.cache.test
  typed_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
)EOF";

class HttpServiceFilterCacheTest : public HttpFilterCacheTest {
public:
  void initializeWithHttpService(const std::string& extra_yaml = "") {
    initialize(absl::StrCat(HttpServiceCacheConfig, extra_yaml));
    prepareCheck();
    request_headers_ = {{":method", "POST"}, {":path", "/foo"}, {":authority", "example.com"}};
  }

  // Makes the next lookup a miss that returns the given check request.
  void expectMiss(std::unique_ptr<envoy::service::auth::v3::CheckRequest> request) {
    auto session = std::make_unique<StrictMock<MockAuthCacheSession>>();
    MockAuthCacheSession& session_ref = *session;
    EXPECT_CALL(*factory_.cache_, createSession()).WillOnce(Return(ByMove(std::move(session))));
    EXPECT_CALL(session_ref, lookup(_, _, _))
        .WillOnce([request = std::move(request)](const RequestAttributes&, const FilterConfig&,
                                                 Http::StreamDecoderFilterCallbacks&) mutable {
          LookupResult result;
          result.request_to_send = std::move(request);
          return result;
        });
  }

  // Runs decodeHeaders() and returns the check request sent to the authorization service.
  envoy::service::auth::v3::CheckRequest sentRequest() {
    envoy::service::auth::v3::CheckRequest sent;
    EXPECT_CALL(*client_, check(_, _, _, _))
        .WillOnce([&sent](Filters::Common::ExtAuthz::RequestCallbacks&,
                          const envoy::service::auth::v3::CheckRequest& request, Tracing::Span&,
                          const StreamInfo::StreamInfo&) { sent = request; });
    filter_->decodeHeaders(request_headers_, true);
    return sent;
  }
};

TEST_F(HttpServiceFilterCacheTest, MissAddsFixedPseudoHeaders) {
  initializeWithHttpService();
  EXPECT_EQ(config_->cacheHttpServiceAuthority(), "auth.example:9002");
  auto request = std::make_unique<envoy::service::auth::v3::CheckRequest>();
  (*request->mutable_attributes()
        ->mutable_request()
        ->mutable_http()
        ->mutable_headers())["authorization"] = "Bearer alice";
  expectMiss(std::move(request));

  const envoy::service::auth::v3::CheckRequest sent = sentRequest();
  const auto& http = sent.attributes().request().http();
  // No data of the downstream request (POST /foo, example.com) is sent.
  EXPECT_EQ(http.headers().size(), 4);
  EXPECT_EQ(http.headers().at("authorization"), "Bearer alice");
  EXPECT_EQ(http.headers().at(":method"), "GET");
  EXPECT_EQ(http.headers().at(":path"), "/");
  EXPECT_EQ(http.headers().at(":authority"), "auth.example:9002");
  EXPECT_EQ(http.method(), "GET");
  EXPECT_EQ(http.path(), "/");
  EXPECT_EQ(http.host(), "auth.example:9002");
}

TEST_F(HttpServiceFilterCacheTest, MissKeepsPseudoHeadersOfTheKey) {
  initializeWithHttpService();
  auto request = std::make_unique<envoy::service::auth::v3::CheckRequest>();
  auto& http_request = *request->mutable_attributes()->mutable_request()->mutable_http();
  (*http_request.mutable_headers())[":path"] = "/foo";
  http_request.set_path("/foo");
  expectMiss(std::move(request));

  const envoy::service::auth::v3::CheckRequest sent = sentRequest();
  const auto& http = sent.attributes().request().http();
  EXPECT_EQ(http.headers().at(":path"), "/foo");
  EXPECT_EQ(http.path(), "/foo");
  EXPECT_EQ(http.headers().at(":method"), "GET");
  EXPECT_EQ(http.headers().at(":authority"), "auth.example:9002");
}

TEST_F(HttpServiceFilterCacheTest, MissAddsFixedPseudoHeadersAsBytes) {
  initializeWithHttpService("encode_raw_headers: true\n");
  auto request = std::make_unique<envoy::service::auth::v3::CheckRequest>();
  auto& key_header = *request->mutable_attributes()
                          ->mutable_request()
                          ->mutable_http()
                          ->mutable_header_map()
                          ->add_headers();
  key_header.set_key(":method");
  key_header.set_raw_value("POST");
  expectMiss(std::move(request));

  const envoy::service::auth::v3::CheckRequest sent = sentRequest();
  const auto& http = sent.attributes().request().http();
  EXPECT_TRUE(http.headers().empty());
  std::map<std::string, std::string> headers;
  for (const auto& header : http.header_map().headers()) {
    EXPECT_TRUE(headers.emplace(header.key(), header.raw_value()).second);
  }
  EXPECT_EQ(headers,
            (std::map<std::string, std::string>{
                {":method", "POST"}, {":path", "/"}, {":authority", "auth.example:9002"}}));
}

TEST_F(HttpServiceFilterCacheTest, BypassSendsTheUsualRequest) {
  initializeWithHttpService();
  expectSession(nullptr);
  const envoy::service::auth::v3::CheckRequest sent = sentRequest();
  const auto& http = sent.attributes().request().http();
  EXPECT_EQ(http.headers().at(":method"), "POST");
  EXPECT_EQ(http.headers().at(":path"), "/foo");
  EXPECT_EQ(http.headers().at(":authority"), "example.com");
}

TEST_F(HttpFilterCacheTest, GrpcServiceMissSendsOnlyTheKeyFields) {
  initializeWithCache();
  EXPECT_FALSE(config_->cacheHttpServiceAuthority().has_value());
  expectSession(nullptr, true);
  EXPECT_CALL(*client_, check(_, _, _, _))
      .WillOnce([](Filters::Common::ExtAuthz::RequestCallbacks&,
                   const envoy::service::auth::v3::CheckRequest& request, Tracing::Span&,
                   const StreamInfo::StreamInfo&) {
        EXPECT_TRUE(request.attributes().request().http().headers().empty());
        EXPECT_TRUE(request.attributes().request().http().method().empty());
      });
  filter_->decodeHeaders(request_headers_, true);
}

// The destination labels are the same for every request, so the filter adds them on a miss.
TEST_F(HttpFilterCacheTest, MissAddsDestinationLabels) {
  TestUtility::loadFromYaml(R"EOF(
node:
  metadata:
    labels:
      env: prod
)EOF",
                            factory_context_.bootstrap_);
  initializeWithCache("bootstrap_metadata_labels_key: labels\n");
  expectSession(nullptr, true);
  EXPECT_CALL(*client_, check(_, _, _, _))
      .WillOnce([](Filters::Common::ExtAuthz::RequestCallbacks&,
                   const envoy::service::auth::v3::CheckRequest& request, Tracing::Span&,
                   const StreamInfo::StreamInfo&) {
        const auto& labels = request.attributes().destination().labels();
        ASSERT_EQ(labels.size(), 1);
        EXPECT_EQ(labels.at("env"), "prod");
        EXPECT_EQ(request.attributes().request().http().path(), "/built-by-cache");
      });
  filter_->decodeHeaders(request_headers_, true);
}

// The principals and the TLS session change per connection and are not part of the key, so a miss
// does not send them, even with include_tls_session. A bypass builds the request as usual.
TEST_F(HttpFilterCacheTest, MissDoesNotAddConnectionFields) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  const std::vector<std::string> peer_sans{"spiffe://client"};
  const std::vector<std::string> local_sans{"spiffe://server"};
  const std::string sni = "example.com";
  ON_CALL(*ssl, uriSanPeerCertificate()).WillByDefault(Return(peer_sans));
  ON_CALL(*ssl, uriSanLocalCertificate()).WillByDefault(Return(local_sans));
  ON_CALL(*ssl, sni()).WillByDefault(ReturnRef(sni));

  for (const bool miss : {false, true}) {
    SCOPED_TRACE(miss ? "miss" : "bypass");
    initializeWithCache("include_tls_session: true\n");
    ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
    expectSession(nullptr, miss);
    EXPECT_CALL(*client_, check(_, _, _, _))
        .WillOnce([miss](Filters::Common::ExtAuthz::RequestCallbacks&,
                         const envoy::service::auth::v3::CheckRequest& request, Tracing::Span&,
                         const StreamInfo::StreamInfo&) {
          const auto& attributes = request.attributes();
          EXPECT_EQ(attributes.has_tls_session(), !miss);
          EXPECT_EQ(attributes.source().principal(), miss ? "" : "spiffe://client");
          EXPECT_EQ(attributes.destination().principal(), miss ? "" : "spiffe://server");
        });
    filter_->decodeHeaders(request_headers_, true);
  }
}

// Substitutions in the headers the clients add to every check request would send request data
// that is not part of the cache key.
TEST_F(HttpFilterCacheTest, RejectsSubstitutionsInAddedHeaders) {
  const auto create = [this](const std::string& yaml) {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
    TestUtility::loadFromYaml(absl::StrCat(yaml, R"EOF(
cache:
  name: envoy.http.ext_authz.cache.test
  typed_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
)EOF"),
                              proto_config);
    absl::Status creation_status = absl::OkStatus();
    FilterConfig config(proto_config, *stats_store_.rootScope(), *stats_store_.rootScope(), "",
                        factory_context_, creation_status);
    return creation_status;
  };

  EXPECT_OK(create(R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
  initial_metadata:
  - key: x-literal
    value: fixed
)EOF"));

  for (const std::string yaml : {
           R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
  initial_metadata:
  - key: x-literal
    value: fixed
  - key: x-path
    value: "%REQ(:path)%"
)EOF",
           R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
  initial_metadata:
  - key: x-path
    raw_value: "JVJFUSg6cGF0aCkl"
)EOF",
           R"EOF(
http_service:
  server_uri:
    uri: http://auth.example:9002/check
    cluster: ext_authz_server
    timeout: 0.25s
  authorization_request:
    headers_to_add:
    - key: x-path
      value: "%REQ(:path)%"
)EOF"}) {
    EXPECT_THAT(create(yaml), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                       testing::HasSubstr("must be literal")))
        << yaml;
  }
}

TEST_F(HttpFilterCacheTest, NoCacheConfigured) {
  initialize(R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
)EOF");
  prepareCheck();
  request_headers_ = {{":method", "GET"}, {":path", "/foo"}, {":authority", "example.com"}};
  EXPECT_EQ(config_->authCache(), nullptr);
  expectCheck("/foo");
  filter_->decodeHeaders(request_headers_, true);
}

} // namespace
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
