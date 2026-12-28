#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"

#include "source/common/common/empty_string.h"
#include "source/common/http/headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/extensions/filters/common/ext_authz/ext_authz_http_impl.h"

#include "test/extensions/filters/common/ext_authz/mocks.h"
#include "test/extensions/filters/common/ext_authz/test_common.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AllOf;
using testing::Eq;
using testing::InSequence;
using testing::Return;
using testing::ReturnRef;
using testing::WhenDynamicCastTo;

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace ExtAuthz {
namespace {

struct SendRequestOpts {
  const std::string body_content = EMPTY_STRING;
  bool use_raw_body = false;
  bool encode_raw_headers = false;
};

class ExtAuthzHttpClientTest : public testing::Test {
public:
  ExtAuthzHttpClientTest() : async_request_{&async_client_} { initialize(EMPTY_STRING); }

  void initialize(const std::string& yaml) {
    config_ = createConfig(yaml);
    client_ = std::make_unique<RawHttpClientImpl>(cm_, config_);
    ON_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillByDefault(ReturnRef(async_client_));
  }

  ClientConfigSharedPtr createConfig(const std::string& yaml = EMPTY_STRING, uint32_t timeout = 250,
                                     const std::string& path_prefix = "/bar") {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config{};
    if (yaml.empty()) {
      const std::string default_yaml = R"EOF(
        http_service:
          server_uri:
            uri: "ext_authz:9000"
            cluster: "ext_authz"
            timeout: 0.25s

          authorization_request:
            headers_to_add:
            - key: "x-authz-header1"
              value: "value"
            - key: "x-authz-header2"
              value: "value"

          authorization_response:
            allowed_upstream_headers:
              patterns:
              - exact: Bar
                ignore_case: true
              - prefix: "X-"
                ignore_case: true
            allowed_upstream_headers_to_append:
              patterns:
              - exact: Alice
                ignore_case: true
              - prefix: "Append-"
                ignore_case: true
            allowed_client_headers:
              patterns:
              - exact: Foo
                ignore_case: true
              - prefix: "X-"
                ignore_case: true
            allowed_client_headers_on_success:
              patterns:
              - prefix: "X-Downstream-"
                ignore_case: true
        )EOF";
      TestUtility::loadFromYaml(default_yaml, proto_config);
    } else {
      TestUtility::loadFromYaml(yaml, proto_config);
    }

    cm_.initializeThreadLocalClusters({"ext_authz"});
    const std::string path_prefix_value =
        yaml.empty() ? path_prefix : proto_config.http_service().path_prefix();
    return std::make_shared<ClientConfig>(proto_config, timeout, path_prefix_value,
                                          factory_context_);
  }

  void dynamicMetadataTest(CheckStatus status, const std::string& http_status) {
    const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      authorization_response:
        dynamic_metadata_from_headers:
          patterns:
          - prefix: "X-Metadata-"
            ignore_case: true
    failure_mode_allow: true
    )EOF";

    initialize(yaml);
    envoy::service::auth::v3::CheckRequest request;
    client_->check(request_callbacks_, request, parent_span_, stream_info_);

    Protobuf::Struct expected_dynamic_metadata;
    auto* metadata_fields = expected_dynamic_metadata.mutable_fields();
    (*metadata_fields)["x-metadata-header-0"] = ValueUtil::stringValue("zero");
    (*metadata_fields)["x-metadata-header-1"] = ValueUtil::stringValue("2");
    (*metadata_fields)["x-metadata-header-2"] = ValueUtil::stringValue("4");

    // When we call onSuccess() at the bottom of the test we expect that all the
    // dynamic metadata values that we set above to be present in the authz Response
    // below.
    Response authz_response;
    authz_response.status = status;
    authz_response.dynamic_metadata = expected_dynamic_metadata;
    EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                        AuthzResponseNoAttributes(authz_response))));

    const HeaderValueOptionVector http_response_headers = TestCommon::makeHeaderValueOption({
        {":status", http_status, false},
        {"bar", "nope", false},
        {"x-metadata-header-0", "zero", false},
        {"x-metadata-header-1", "2", false},
        {"x-foo", "nah", false},
        {"x-metadata-header-2", "4", false},
    });
    Http::ResponseMessagePtr http_response = TestCommon::makeMessageResponse(http_response_headers);
    client_->onSuccess(async_request_, std::move(http_response));
  }

  Http::RequestMessagePtr sendRequest(absl::node_hash_map<std::string, std::string>&& headers,
                                      SendRequestOpts opts = {}) {
    envoy::service::auth::v3::CheckRequest request{};
    if (opts.encode_raw_headers) {
      auto mutable_headers = request.mutable_attributes()
                                 ->mutable_request()
                                 ->mutable_http()
                                 ->mutable_header_map()
                                 ->mutable_headers();
      for (const auto& header : headers) {
        auto* new_header = mutable_headers->Add();
        new_header->set_key(header.first);
        new_header->set_raw_value(header.second);
      }
    } else {
      auto mutable_headers =
          request.mutable_attributes()->mutable_request()->mutable_http()->mutable_headers();
      for (const auto& header : headers) {
        (*mutable_headers)[header.first] = header.second;
      }
    }

    if (opts.use_raw_body) {
      *request.mutable_attributes()->mutable_request()->mutable_http()->mutable_raw_body() =
          opts.body_content;
    } else {
      *request.mutable_attributes()->mutable_request()->mutable_http()->mutable_body() =
          opts.body_content;
    }

    Http::RequestMessagePtr message_ptr;
    EXPECT_CALL(async_client_, send_(_, _, _))
        .WillOnce(
            [&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                const Envoy::Http::AsyncClient::RequestOptions) -> Http::AsyncClient::Request* {
              message_ptr = std::move(message);
              return nullptr;
            });

    const auto expected_headers = TestCommon::makeHeaderValueOption({{":status", "200", false}});
    const auto authz_response = TestCommon::makeAuthzResponse(CheckStatus::OK);
    auto check_response = TestCommon::makeMessageResponse(expected_headers);

    client_->check(request_callbacks_, request, parent_span_, stream_info_);
    EXPECT_CALL(request_callbacks_,
                onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));
    client_->onSuccess(async_request_, std::move(check_response));

    return message_ptr;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  NiceMock<Upstream::MockClusterManager> cm_;
  NiceMock<Http::MockAsyncClient> async_client_;
  NiceMock<Http::MockAsyncClientRequest> async_request_;
  ClientConfigSharedPtr config_;
  std::unique_ptr<RawHttpClientImpl> client_;
  MockRequestCallbacks request_callbacks_;
  Tracing::MockSpan parent_span_;
  Tracing::MockSpan child_span_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;

  // The stream info of the request to the authorization server, whose response code details tell
  // a response the authorization server sent from a local reply.
  void setResponseCodeDetails(absl::string_view details) {
    request_stream_info_.setResponseCodeDetails(details);
    ON_CALL(async_request_, asyncStreamInfo())
        .WillByDefault(Return(OptRef<const StreamInfo::StreamInfo>(request_stream_info_)));
  }

  void initializePropagateErrorResponse() {
    initialize(R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      propagate_error_response: true
      authorization_response:
        allowed_client_headers:
          patterns:
          - exact: "x-error-detail"
            ignore_case: true
          - exact: "x-envoy-auth-headers-to-remove"
            ignore_case: true
        dynamic_metadata_from_headers:
          patterns:
          - exact: "x-metadata"
            ignore_case: true
    )EOF");
  }

  Http::ResponseMessagePtr makePropagatedErrorResponse() {
    return TestCommon::makeMessageResponse(
        TestCommon::makeHeaderValueOption({
            {":status", "503", false},
            {"x-error-detail", "backend down", false},
            {"x-metadata", "meta", false},
            {"x-not-allowed", "internal", false},
            {"x-envoy-auth-headers-to-remove", "x-error-detail", false},
        }),
        propagated_body_);
  }

  NiceMock<StreamInfo::MockStreamInfo> request_stream_info_;
  const std::string propagated_body_{"authorization backend unavailable"};
};

// Verify ClientConfig could be built directly from HttpService and that the
// fields get wired correctly.
TEST_F(ExtAuthzHttpClientTest, ClientConfigFromHttpService) {
  envoy::extensions::filters::http::ext_authz::v3::HttpService http_service;
  http_service.mutable_server_uri()->set_uri("ext_authz:9000");
  http_service.mutable_server_uri()->set_cluster("ext_authz");
  http_service.mutable_server_uri()->mutable_timeout()->set_seconds(0);
  http_service.set_path_prefix("/prefix");
  // Add one header to add to request to exercise header parser creation.
  auto* add = http_service.mutable_authorization_request()->add_headers_to_add();
  add->set_key("x-added");
  add->set_value("v");

  auto cfg = std::make_shared<ClientConfig>(http_service, /*encode_raw_headers=*/true,
                                            /*timeout_ms=*/123, factory_context_);
  EXPECT_EQ(cfg->cluster(), "ext_authz");
  EXPECT_EQ(cfg->pathPrefix(), "/prefix");
  EXPECT_TRUE(cfg->pathOverride().empty());
  EXPECT_FALSE(cfg->propagateErrorResponse());
  EXPECT_EQ(cfg->timeout(), std::chrono::milliseconds{123});
  EXPECT_TRUE(cfg->encodeRawHeaders());
}

// Verify that propagate_error_response is wired through both ClientConfig constructors.
TEST_F(ExtAuthzHttpClientTest, ClientConfigWithPropagateErrorResponse) {
  envoy::extensions::filters::http::ext_authz::v3::HttpService http_service;
  http_service.mutable_server_uri()->set_uri("ext_authz:9000");
  http_service.mutable_server_uri()->set_cluster("ext_authz");
  http_service.mutable_server_uri()->mutable_timeout()->set_seconds(0);
  http_service.set_propagate_error_response(true);
  auto per_route_cfg = std::make_shared<ClientConfig>(http_service, /*encode_raw_headers=*/false,
                                                      /*timeout_ms=*/456, factory_context_);
  EXPECT_TRUE(per_route_cfg->propagateErrorResponse());

  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
  *proto_config.mutable_http_service() = http_service;
  auto filter_cfg = std::make_shared<ClientConfig>(proto_config, /*timeout=*/250,
                                                   /*path_prefix=*/"", factory_context_);
  EXPECT_TRUE(filter_cfg->propagateErrorResponse());
  EXPECT_FALSE(config_->propagateErrorResponse());
}

TEST_F(ExtAuthzHttpClientTest, ClientConfigFromHttpServiceWithPathOverride) {
  envoy::extensions::filters::http::ext_authz::v3::HttpService http_service;
  http_service.mutable_server_uri()->set_uri("ext_authz:9000");
  http_service.mutable_server_uri()->set_cluster("ext_authz");
  http_service.mutable_server_uri()->mutable_timeout()->set_seconds(0);
  http_service.set_path_override("/override");
  auto cfg = std::make_shared<ClientConfig>(http_service, /*encode_raw_headers=*/false,
                                            /*timeout_ms=*/456, factory_context_);
  EXPECT_EQ(cfg->pathPrefix(), "");
  EXPECT_EQ(cfg->pathOverride(), "/override");
}

TEST_F(ExtAuthzHttpClientTest, StreamInfo) {
  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);
  EXPECT_EQ(client_->streamInfo(), nullptr);
  auto check_response = TestCommon::makeMessageResponse(
      TestCommon::makeHeaderValueOption({{":status", "200", false}}));
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client_->onSuccess(async_request_, std::move(check_response));
}

// Test HTTP client config default values.
TEST_F(ExtAuthzHttpClientTest, ClientConfig) {
  const Http::LowerCaseString foo{"foo"};
  const Http::LowerCaseString bar{"bar"};
  const Http::LowerCaseString alice{"alice"};

  // Check allowed client headers.
  EXPECT_TRUE(config_->clientHeaderMatchers()->matches(Http::Headers::get().Status.get()));
  EXPECT_TRUE(config_->clientHeaderMatchers()->matches(Http::Headers::get().ContentLength.get()));
  EXPECT_FALSE(config_->clientHeaderMatchers()->matches(Http::Headers::get().Path.get()));
  EXPECT_FALSE(config_->clientHeaderMatchers()->matches(Http::Headers::get().Host.get()));
  EXPECT_TRUE(config_->clientHeaderMatchers()->matches(Http::Headers::get().WWWAuthenticate.get()));
  EXPECT_FALSE(config_->clientHeaderMatchers()->matches(Http::CustomHeaders::get().Origin.get()));
  EXPECT_TRUE(config_->clientHeaderMatchers()->matches(foo.get()));

  // Check allowed upstream headers.
  EXPECT_TRUE(config_->upstreamHeaderMatchers()->matches(bar.get()));

  // Check allowed upstream headers to append.
  EXPECT_TRUE(config_->upstreamHeaderToAppendMatchers()->matches(alice.get()));

  // Check other attributes.
  EXPECT_EQ(config_->pathPrefix(), "/bar");
  EXPECT_EQ(config_->cluster(), "ext_authz");
  EXPECT_EQ(config_->tracingName(), "async ext_authz egress");
  EXPECT_EQ(config_->timeout(), std::chrono::milliseconds{250});
}

// Test default allowed client and upstream headers in the HTTP client.
TEST_F(ExtAuthzHttpClientTest, TestDefaultAllowedClientAndUpstreamHeaders) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
  failure_mode_allow: true
  )EOF";

  initialize(yaml);

  // Check allowed client headers.
  EXPECT_TRUE(config_->clientHeaderMatchers()->matches(Http::Headers::get().ContentLength.get()));
  EXPECT_FALSE(config_->clientHeaderMatchers()->matches(Http::Headers::get().Host.get()));

  // Check allowed upstream headers.
  EXPECT_FALSE(
      config_->upstreamHeaderMatchers()->matches(Http::Headers::get().ContentLength.get()));
}

TEST_F(ExtAuthzHttpClientTest, PathPrefixShouldBeSanitized) {
  auto empty_config = createConfig(EMPTY_STRING, 250, "");
  EXPECT_TRUE(empty_config->pathPrefix().empty());

  auto slash_prefix_config = createConfig(EMPTY_STRING, 250, "/the_prefix");
  EXPECT_EQ(slash_prefix_config->pathPrefix(), "/the_prefix");

  EXPECT_THROW_WITH_MESSAGE(createConfig(EMPTY_STRING, 250, "the_prefix"), EnvoyException,
                            "path_prefix should start with \"/\".");
}

// Verify path_override completely replaces the path (no prefix of original path).
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithPathOverride) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    path_override: "/auth"
  )EOF";
  initialize(yaml);
  Http::RequestMessagePtr message_ptr = sendRequest({{":path", "/hello"}, {"foo", "bar"}});
  EXPECT_EQ(message_ptr->headers().getPathValue(), "/auth");
}

// Same input path /hello but with path_prefix /auth yields /auth/hello.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithPathPrefixSameInput) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    path_prefix: "/auth"
  )EOF";
  initialize(yaml);
  Http::RequestMessagePtr message_ptr = sendRequest({{":path", "/hello"}, {"foo", "bar"}});
  EXPECT_EQ(message_ptr->headers().getPathValue(), "/auth/hello");
}

// Verify only one of path_prefix or path_override may be set.
TEST_F(ExtAuthzHttpClientTest, PathPrefixAndPathOverrideMutuallyExclusive) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    path_prefix: "/prefix"
    path_override: "/override"
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(createConfig(yaml), EnvoyException,
                            "Only one of path_prefix or path_override may be set, not both.");
}

// Verify path_override must start with /.
TEST_F(ExtAuthzHttpClientTest, PathOverrideMustStartWithSlash) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    path_override: "no-leading-slash"
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(createConfig(yaml), EnvoyException,
                            "path_override should start with \"/\".");
}

// Verify request body is set correctly when the normal body is empty and raw body is set.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithRawBody) {
  Http::RequestMessagePtr message_ptr = sendRequest(
      {{":path", "/foo"}, {"foo", "bar"}}, {/*body_content=*/"raw_body", /*use_raw_body=*/true});

  EXPECT_EQ(message_ptr->bodyAsString(), "raw_body");
}

// Verify request body is set correctly when the normal body is set and raw body is empty.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithBody) {
  Http::RequestMessagePtr message_ptr = sendRequest(
      {{":path", "/foo"}, {"foo", "bar"}}, {/*body_content=*/"body", /*use_raw_body=*/false});

  EXPECT_EQ(message_ptr->bodyAsString(), "body");
}

// Test the client when a request contains Content-Length greater than 0.
TEST_F(ExtAuthzHttpClientTest, ContentLengthEqualZero) {
  Http::RequestMessagePtr message_ptr =
      sendRequest({{Http::Headers::get().ContentLength.get(), std::string{"47"}},
                   {Http::Headers::get().Method.get(), std::string{"POST"}}});

  EXPECT_EQ(message_ptr->headers().getContentLengthValue(), "0");
  EXPECT_EQ(message_ptr->headers().getMethodValue(), "POST");
}

// Test the client when a request contains Content-Length greater than 0.
TEST_F(ExtAuthzHttpClientTest, ContentLengthEqualZeroWithAllowedHeaders) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    authorization_request:
      allowed_headers:
        patterns:
        - exact: content-length
  failure_mode_allow: true
  )EOF";

  initialize(yaml);

  Http::RequestMessagePtr message_ptr =
      sendRequest({{Http::Headers::get().ContentLength.get(), std::string{"47"}},
                   {Http::Headers::get().Method.get(), std::string{"POST"}}});

  EXPECT_EQ(message_ptr->headers().getContentLengthValue(), "0");
  EXPECT_EQ(message_ptr->headers().getMethodValue(), "POST");
}

// Test the client when the config has raw headers enabled. Should read from request's header_map
// instead of header.
TEST_F(ExtAuthzHttpClientTest, EncodeRawHeaders) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
  encode_raw_headers: true
  )EOF";

  initialize(yaml);

  SendRequestOpts opts;
  opts.encode_raw_headers = true;
  Http::RequestMessagePtr message_ptr =
      sendRequest({{Http::Headers::get().ContentLength.get(), std::string{"47"}},
                   {Http::Headers::get().Method.get(), std::string{"POST"}}},
                  opts);

  EXPECT_EQ(message_ptr->headers().getContentLengthValue(), "0");
  EXPECT_EQ(message_ptr->headers().getMethodValue(), "POST");
}

// Verify client response when authorization server returns a 200 OK.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOk) {
  const auto expected_headers = TestCommon::makeHeaderValueOption({{":status", "200", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(CheckStatus::OK);
  auto check_response = TestCommon::makeMessageResponse(expected_headers);
  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));
  client_->onSuccess(async_request_, std::move(check_response));
}

using HeaderValuePair = std::pair<const Http::LowerCaseString, const std::string>;

// Verify client response headers when authorization_headers_to_add is configured.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithAddedAuthzHeaders) {
  const auto expected_headers = TestCommon::makeHeaderValueOption(
      {{":status", "200", false}, {"x-downstream-ok", "1", false}, {"x-upstream-ok", "1", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(
      CheckStatus::OK, Http::Code::OK, EMPTY_STRING, TestCommon::makeHeaderValueOption({}),
      // By default, the value of envoy.config.core.v3.HeaderValueOption.append is true.
      TestCommon::makeHeaderValueOption({{"x-downstream-ok", "1", true}}));
  auto check_response = TestCommon::makeMessageResponse(expected_headers);
  envoy::service::auth::v3::CheckRequest request;
  auto mutable_headers =
      request.mutable_attributes()->mutable_request()->mutable_http()->mutable_headers();
  (*mutable_headers)[std::string{":x-authz-header2"}] = std::string{"forged-value"};
  // Expect that header1 will be added and header2 correctly overwritten. Due to this behavior, the
  // append property of header value option should always be false.
  const HeaderValuePair header1{"x-authz-header1", "value"};
  const HeaderValuePair header2{"x-authz-header2", "value"};
  EXPECT_CALL(async_client_,
              send_(AllOf(ContainsPairAsHeader(header1), ContainsPairAsHeader(header2)), _, _));
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Check for child span tagging when the request is allowed.
  EXPECT_CALL(child_span_, setTag(Eq("ext_authz_http_status"), Eq("OK")));
  EXPECT_CALL(child_span_, setTag(Eq("ext_authz_status"), Eq("ext_authz_ok")));
  client_->onBeforeFinalizeUpstreamSpan(child_span_, &check_response->headers());

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));
  client_->onSuccess(async_request_, std::move(check_response));
}

// Verify client response headers when authorization_headers_to_add is configured with value from
// stream info.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithAddedAuthzHeadersFromStreamInfo) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    authorization_request:
      headers_to_add:
      - key: "x-authz-header1"
        value: "%REQ(x-request-id)%"
  failure_mode_allow: true
  )EOF";

  initialize(yaml);

  const auto expected_headers = TestCommon::makeHeaderValueOption({{":status", "200", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(CheckStatus::OK);
  auto check_response = TestCommon::makeMessageResponse(expected_headers);

  const HeaderValuePair expected_header{"x-authz-header1", "123"};
  EXPECT_CALL(async_client_, send_(ContainsPairAsHeader(expected_header), _, _));

  Http::TestRequestHeaderMapImpl request_headers;
  request_headers.addCopy(Http::LowerCaseString(std::string("x-request-id")),
                          expected_header.second);

  StreamInfo::MockStreamInfo stream_info;
  EXPECT_CALL(stream_info, getRequestHeaders()).WillOnce(Return(&request_headers));

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));
  client_->onSuccess(async_request_, std::move(check_response));
}

// Verify client response headers when allow_upstream_headers is configured.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithAllowHeader) {
  const std::string empty_body{};
  const auto expected_headers =
      TestCommon::makeHeaderValueOption({{"x-baz", "foo", false}, {"bar", "foo", false}});
  const auto authz_response =
      TestCommon::makeAuthzResponse(CheckStatus::OK, Http::Code::OK, empty_body, expected_headers);

  envoy::service::auth::v3::CheckRequest request;
  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  const auto check_response_headers =
      TestCommon::makeHeaderValueOption({{":status", "200", false},
                                         {":path", "/bar", false},
                                         {":method", "post", false},
                                         {"content-length", "post", false},
                                         {"bar", "foo", false},
                                         {"x-baz", "foo", false},
                                         {"foobar", "foo", false}});

  auto message_response = TestCommon::makeMessageResponse(check_response_headers);
  client_->onSuccess(async_request_, std::move(message_response));
}

// Verify headers present in x-envoy-auth-headers-to-remove make it into the
// Response correctly.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithHeadersToRemove) {
  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // When we call onSuccess() at the bottom of the test we expect that all the
  // headers-to-remove in that http response to have been correctly extracted
  // and inserted into the authz Response just below.
  Response authz_response;
  authz_response.status = CheckStatus::OK;
  authz_response.headers_to_remove.emplace_back("remove-me");
  authz_response.headers_to_remove.emplace_back("remove-me-too");
  authz_response.headers_to_remove.emplace_back("remove-me-also");
  authz_response.headers_to_remove.emplace_back("this is a valid header value but invalid name");
  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(authz_response))));

  const HeaderValueOptionVector http_response_headers = TestCommon::makeHeaderValueOption({
      {":status", "200", false},
      {"x-envoy-auth-headers-to-remove", " ,remove-me,, ,  remove-me-too , ", false},
      {"x-envoy-auth-headers-to-remove", " remove-me-also ", false},
      // This should not cause an error in the HTTP client. It should transparently pass it through
      // to the filter (which will then SKIP the header later).
      {"x-envoy-auth-headers-to-remove", "this is a valid header value but invalid name", false},
  });
  Http::ResponseMessagePtr http_response = TestCommon::makeMessageResponse(http_response_headers);
  client_->onSuccess(async_request_, std::move(http_response));
}

// Test the client when an OK response is received with dynamic metadata in that OK response.
TEST_F(ExtAuthzHttpClientTest, AuthorizationOkWithDynamicMetadata) {
  dynamicMetadataTest(CheckStatus::OK, "200");
}

// Test the client when a denied response is received with dynamic metadata in the denied response.
TEST_F(ExtAuthzHttpClientTest, AuthorizationDeniedWithDynamicMetadata) {
  dynamicMetadataTest(CheckStatus::Denied, "403");
}

// Test the client when a denied response is received.
TEST_F(ExtAuthzHttpClientTest, AuthorizationDenied) {
  const auto expected_headers = TestCommon::makeHeaderValueOption({{":status", "403", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(
      CheckStatus::Denied, Http::Code::Forbidden, EMPTY_STRING, expected_headers);
  auto check_response = TestCommon::makeMessageResponse(expected_headers);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Check for child span tagging when the request is denied.
  EXPECT_CALL(child_span_, setTag(Eq("ext_authz_http_status"), Eq("Forbidden")));
  EXPECT_CALL(child_span_, setTag(Eq("ext_authz_status"), Eq("ext_authz_unauthorized")));
  client_->onBeforeFinalizeUpstreamSpan(child_span_, &check_response->headers());

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzDeniedResponse(authz_response))));
  client_->onSuccess(async_request_, TestCommon::makeMessageResponse(expected_headers));
}

// Verify client response headers and body when the authorization server denies the request.
TEST_F(ExtAuthzHttpClientTest, AuthorizationDeniedWithAllAttributes) {
  const auto expected_body = std::string{"test"};
  const auto expected_headers = TestCommon::makeHeaderValueOption(
      {{":status", "401", false}, {"foo", "bar", false}, {"x-foobar", "bar", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(
      CheckStatus::Denied, Http::Code::Unauthorized, expected_body, expected_headers);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzDeniedResponse(authz_response))));
  client_->onSuccess(async_request_,
                     TestCommon::makeMessageResponse(expected_headers, expected_body));
}

// Verify client response headers when the authorization server denies the request and
// allowed_client_headers is configured.
TEST_F(ExtAuthzHttpClientTest, AuthorizationDeniedAndAllowedClientHeaders) {
  const auto expected_body = std::string{"test"};
  const auto authz_response = TestCommon::makeAuthzResponse(
      CheckStatus::Denied, Http::Code::Unauthorized, expected_body,
      TestCommon::makeHeaderValueOption(
          {{"x-foo", "bar", false}, {":status", "401", false}, {"foo", "bar", false}}),
      TestCommon::makeHeaderValueOption({}));

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);
  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzDeniedResponse(authz_response))));
  const auto check_response_headers = TestCommon::makeHeaderValueOption({{":method", "post", false},
                                                                         {"x-foo", "bar", false},
                                                                         {":status", "401", false},
                                                                         {"foo", "bar", false}});
  client_->onSuccess(async_request_,
                     TestCommon::makeMessageResponse(check_response_headers, expected_body));
}

// Test the client when an unknown error occurs.
TEST_F(ExtAuthzHttpClientTest, AuthorizationRequestError) {
  envoy::service::auth::v3::CheckRequest request;

  auto authz_response = Response{};
  authz_response.status = CheckStatus::Error;

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzErrorResponse(authz_response))));
  client_->onFailure(async_request_, Http::AsyncClient::FailureReason::Reset);
}

// Test the client when a call to authorization server returns a 5xx error status.
TEST_F(ExtAuthzHttpClientTest, AuthorizationRequest5xxError) {
  Http::ResponseMessagePtr check_response(new Http::ResponseMessageImpl(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
  envoy::service::auth::v3::CheckRequest request;

  auto authz_response = Response{};
  authz_response.status = CheckStatus::Error;

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzErrorResponse(authz_response))));
  client_->onSuccess(async_request_, std::move(check_response));
}

// Test that HTTP call failure leaves status_code unset. This allows the filter to use
// status_on_error configuration instead of a hardcoded value.
TEST_F(ExtAuthzHttpClientTest, HttpCallFailureDoesNotSetStatusCode) {
  envoy::service::auth::v3::CheckRequest request;

  // Expected: status_code should be unset (0), not Forbidden.
  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->onFailure(async_request_, Http::AsyncClient::FailureReason::Reset);
}

// Test that HTTP 5xx response leaves status_code unset. This allows the filter to use
// status_on_error configuration instead of a hardcoded value.
TEST_F(ExtAuthzHttpClientTest, Http5xxResponseDoesNotSetStatusCode) {
  Http::ResponseMessagePtr check_response(new Http::ResponseMessageImpl(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
  envoy::service::auth::v3::CheckRequest request;

  // Expected: status_code should be unset (0), not Forbidden.
  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->onSuccess(async_request_, std::move(check_response));
}

// Test that with propagate_error_response set, a 5xx response the authorization server sent
// becomes an error that carries its status code, body, allowed client headers and dynamic
// metadata. The allowed list names the headers-to-remove storage header, so the test also shows
// that header is removed before the copy.
TEST_F(ExtAuthzHttpClientTest, Http5xxResponseWithPropagateErrorResponse) {
  initializePropagateErrorResponse();
  setResponseCodeDetails(StreamInfo::ResponseCodeDetails::get().ViaUpstream);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = Http::Code::ServiceUnavailable;
  expected_response.body = propagated_body_;
  expected_response.headers_to_set = {{":status", "503"}, {"x-error-detail", "backend down"}};

  Protobuf::Struct expected_dynamic_metadata;
  (*expected_dynamic_metadata.mutable_fields())["x-metadata"] = ValueUtil::stringValue("meta");

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))))
      .WillOnce([&expected_dynamic_metadata](ResponsePtr& response) {
        EXPECT_TRUE(TestUtility::protoEqual(response->dynamic_metadata, expected_dynamic_metadata));
        EXPECT_TRUE(response->headers_to_append.empty());
        EXPECT_TRUE(response->response_headers_to_add.empty());
      });
  client_->onSuccess(async_request_, makePropagatedErrorResponse());
}

// Test that propagate_error_response leaves a 5xx local reply, such as the router's 504 for a
// timed-out check, a bare error, so the filter still uses status_on_error.
TEST_F(ExtAuthzHttpClientTest, Http5xxLocalReplyWithPropagateErrorResponseIsNotPropagated) {
  initializePropagateErrorResponse();
  setResponseCodeDetails(StreamInfo::ResponseCodeDetails::get().ResponseTimeout);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->onSuccess(async_request_, makePropagatedErrorResponse());
}

// Test that propagate_error_response propagates nothing when the request has no stream info to
// show that the upstream sent the response.
TEST_F(ExtAuthzHttpClientTest, Http5xxWithoutStreamInfoWithPropagateErrorResponseIsNotPropagated) {
  initializePropagateErrorResponse();

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->onSuccess(async_request_, makePropagatedErrorResponse());
}

// Test that propagate_error_response leaves a 4xx response denied as before.
TEST_F(ExtAuthzHttpClientTest, Http4xxResponseWithPropagateErrorResponseIsDenied) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    propagate_error_response: true
  )EOF";
  initialize(yaml);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  const auto headers = TestCommon::makeHeaderValueOption({{":status", "401", false}});
  const auto authz_response = TestCommon::makeAuthzResponse(
      CheckStatus::Denied, Http::Code::Unauthorized, "denied", headers);
  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzDeniedResponse(authz_response))));
  client_->onSuccess(async_request_, TestCommon::makeMessageResponse(headers, "denied"));
}

// Test that propagate_error_response has nothing to send when the call to the authorization
// server fails, so status_code stays unset and the filter uses status_on_error.
TEST_F(ExtAuthzHttpClientTest, HttpCallFailureWithPropagateErrorResponseDoesNotSetStatusCode) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    propagate_error_response: true
  )EOF";
  initialize(yaml);

  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->onFailure(async_request_, Http::AsyncClient::FailureReason::Reset);
}

// Test that missing cluster leaves status_code unset. This allows the filter to use
// status_on_error configuration instead of a hardcoded value.
TEST_F(ExtAuthzHttpClientTest, MissingClusterDoesNotSetStatusCode) {
  InSequence s;

  // Expected: status_code should be unset (0), not Forbidden.
  auto expected_response = Response{};
  expected_response.status = CheckStatus::Error;
  expected_response.status_code = static_cast<Http::Code>(0);

  EXPECT_CALL(cm_, getThreadLocalCluster(Eq("ext_authz"))).WillOnce(Return(nullptr));
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).Times(0);
  EXPECT_CALL(request_callbacks_, onComplete_(WhenDynamicCastTo<ResponsePtr&>(
                                      AuthzErrorResponseWithAttributes(expected_response))));
  client_->check(request_callbacks_, envoy::service::auth::v3::CheckRequest{}, parent_span_,
                 stream_info_);
}

// Test the client when the request is canceled.
TEST_F(ExtAuthzHttpClientTest, CancelledAuthorizationRequest) {
  envoy::service::auth::v3::CheckRequest request;

  EXPECT_CALL(async_client_, send_(_, _, _)).WillOnce(Return(&async_request_));
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(async_request_, cancel());
  client_->cancel();
}

// Test the client when the configured cluster is missing/removed.
TEST_F(ExtAuthzHttpClientTest, NoCluster) {
  InSequence s;

  auto authz_response = Response{};
  authz_response.status = CheckStatus::Error;

  EXPECT_CALL(cm_, getThreadLocalCluster(Eq("ext_authz"))).WillOnce(Return(nullptr));
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).Times(0);
  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzErrorResponse(authz_response))));
  client_->check(request_callbacks_, envoy::service::auth::v3::CheckRequest{}, parent_span_,
                 stream_info_);
}

// Test that retry policy is properly configured when set in HttpService.
TEST_F(ExtAuthzHttpClientTest, RetryPolicyConfiguration) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      retry_policy:
        retry_on: "5xx,gateway-error,connect-failure,reset"
        num_retries: 3
        retry_back_off:
          base_interval: 0.5s
          max_interval: 5s
    )EOF";

  initialize(yaml);

  envoy::service::auth::v3::CheckRequest request;

  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
              const Http::AsyncClient::RequestOptions& options) -> Http::AsyncClient::Request* {
            // Verify parsed retry policy is set.
            EXPECT_NE(options.parsed_retry_policy, nullptr);
            // Verify buffer body for retry is enabled.
            EXPECT_TRUE(options.buffer_body_for_retry);
            // Verify retry policy fields from the implementation.
            EXPECT_EQ(options.parsed_retry_policy->numRetries(), 3);
            // Verify backoff configuration.
            EXPECT_TRUE(options.parsed_retry_policy->baseInterval().has_value());
            EXPECT_EQ(options.parsed_retry_policy->baseInterval().value().count(), 500);
            EXPECT_TRUE(options.parsed_retry_policy->maxInterval().has_value());
            EXPECT_EQ(options.parsed_retry_policy->maxInterval().value().count(), 5000);
            return &async_request_;
          });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Cancel the request to clean up.
  EXPECT_CALL(async_request_, cancel());
  client_->cancel();
}

// Test that request works correctly without retry policy.
TEST_F(ExtAuthzHttpClientTest, NoRetryPolicy) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
    )EOF";

  initialize(yaml);

  envoy::service::auth::v3::CheckRequest request;
  Http::AsyncClient::Request* async_request = &async_request_;

  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
              const Http::AsyncClient::RequestOptions& options) -> Http::AsyncClient::Request* {
            // Verify parsed retry policy is not set.
            EXPECT_EQ(options.parsed_retry_policy, nullptr);
            // Verify buffer body for retry is not enabled.
            EXPECT_FALSE(options.buffer_body_for_retry);
            return async_request;
          });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Cancel the request to clean up.
  EXPECT_CALL(async_request_, cancel());
  client_->cancel();
}

// Test that set-cookie headers are properly propagated on successful authorization using
// allowed_client_headers_on_success.
TEST_F(ExtAuthzHttpClientTest, SetCookieHeaderOnSuccess) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      authorization_response:
        allowed_client_headers_on_success:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
          - exact: "x-custom-header"
            ignore_case: true
    )EOF";

  initialize(yaml);

  const auto expected_headers =
      TestCommon::makeHeaderValueOption({{":status", "200", false},
                                         {"set-cookie", "session=abc123", false},
                                         {"x-custom-header", "custom-value", false}});

  Response expected_response = TestCommon::makeAuthzResponse(CheckStatus::OK, Http::Code::OK);
  expected_response.response_headers_to_add = {{"set-cookie", "session=abc123"},
                                               {"x-custom-header", "custom-value"}};

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(expected_response))));
  client_->onSuccess(async_request_, TestCommon::makeMessageResponse(expected_headers));
}

// Test that set-cookie headers are properly propagated on denied authorization using
// allowed_client_headers.
TEST_F(ExtAuthzHttpClientTest, SetCookieHeaderOnDenied) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      authorization_response:
        allowed_client_headers:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
          - exact: "x-auth-error"
            ignore_case: true
    )EOF";

  initialize(yaml);

  const std::string expected_body = "Unauthorized";
  const auto expected_headers =
      TestCommon::makeHeaderValueOption({{":status", "403", false},
                                         {"set-cookie", "error=invalid", false},
                                         {"x-auth-error", "invalid_token", false}});

  Response expected_response =
      TestCommon::makeAuthzResponse(CheckStatus::Denied, Http::Code::Forbidden, expected_body);
  // For denied responses, headers matching allowed_client_headers populate headers_to_set
  // which is used by the ext_authz filter for the local reply.
  // Note: :status is included because toClientMatchers adds default matchers for Status,
  // Content-Length, WWW-Authenticate, and Location when allowed_client_headers is non-empty.
  expected_response.headers_to_set = {
      {":status", "403"}, {"set-cookie", "error=invalid"}, {"x-auth-error", "invalid_token"}};

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzDeniedResponse(expected_response))));
  client_->onSuccess(async_request_,
                     TestCommon::makeMessageResponse(expected_headers, expected_body));
}

// Test that multiple set-cookie headers are properly propagated on successful authorization.
TEST_F(ExtAuthzHttpClientTest, MultipleSetCookieHeadersOnSuccess) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
      authorization_response:
        allowed_client_headers_on_success:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
    )EOF";

  initialize(yaml);

  auto message_response = std::make_unique<Http::ResponseMessageImpl>(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
          {{Http::LowerCaseString(":status"), "200"}}));
  message_response->headers().addCopy(Http::LowerCaseString{"set-cookie"}, "session=abc123");
  message_response->headers().addCopy(Http::LowerCaseString{"set-cookie"}, "user=john");

  Response expected_response = TestCommon::makeAuthzResponse(CheckStatus::OK, Http::Code::OK);
  expected_response.response_headers_to_add = {{"set-cookie", "session=abc123"},
                                               {"set-cookie", "user=john"}};

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(expected_response))));
  client_->onSuccess(async_request_, std::move(message_response));
}

TEST_F(ExtAuthzHttpClientTest, AppendMatchers) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    authorization_response:
      allowed_upstream_headers_to_append:
        patterns:
        - exact: "x-append-me"
  )EOF";

  initialize(yaml);

  auto message_response = std::make_unique<Http::ResponseMessageImpl>(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
          {{Http::LowerCaseString(":status"), "200"},
           {Http::LowerCaseString("x-append-me"), "value1"}}));

  Response expected_response = TestCommon::makeAuthzResponse(CheckStatus::OK, Http::Code::OK);
  expected_response.headers_to_add = {{"x-append-me", "value1"}};

  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_,
              onComplete_(WhenDynamicCastTo<ResponsePtr&>(AuthzOkResponse(expected_response))));
  client_->onSuccess(async_request_, std::move(message_response));
}

TEST_F(ExtAuthzHttpClientTest, PathPrefix) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
    path_prefix: "/prefix"
  )EOF";

  initialize(yaml);

  // Explicitly set up getThreadLocalCluster.
  ON_CALL(cm_, getThreadLocalCluster(absl::string_view("ext_authz")))
      .WillByDefault(Return(&cm_.thread_local_cluster_));

  envoy::service::auth::v3::CheckRequest request;
  auto* http_request = request.mutable_attributes()->mutable_request()->mutable_http();
  (*http_request->mutable_headers())[":path"] = "/original";

  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions&) {
        EXPECT_EQ("/prefix/original", message->headers().getPathValue());
        return &async_request_;
      });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Complete the request.
  Http::ResponseMessagePtr response_message(
      new Http::ResponseMessageImpl(Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
          {{Http::LowerCaseString(":status"), "200"}})));
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client_->onSuccess(async_request_, std::move(response_message));
}

TEST_F(ExtAuthzHttpClientTest, PathOverrideReal) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
  )EOF";

  initialize(yaml);

  // Explicitly set up getThreadLocalCluster.
  ON_CALL(cm_, getThreadLocalCluster(absl::string_view("ext_authz")))
      .WillByDefault(Return(&cm_.thread_local_cluster_));

  envoy::service::auth::v3::CheckRequest request;
  auto* http_request = request.mutable_attributes()->mutable_request()->mutable_http();
  (*http_request->mutable_headers())[":path"] = "/original";

  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions&) {
        EXPECT_EQ("/original", message->headers().getPathValue());
        return &async_request_;
      });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  // Complete the request.
  Http::ResponseMessagePtr response_message(
      new Http::ResponseMessageImpl(Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
          {{Http::LowerCaseString(":status"), "200"}})));
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client_->onSuccess(async_request_, std::move(response_message));
}

TEST_F(ExtAuthzHttpClientTest, PathTransformationsWithEncodeRawHeaders) {
  const std::string yaml = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 0.25s
  encode_raw_headers: true
  )EOF";

  initialize(yaml);

  // Explicitly set up getThreadLocalCluster.
  ON_CALL(cm_, getThreadLocalCluster(absl::string_view("ext_authz")))
      .WillByDefault(Return(&cm_.thread_local_cluster_));

  // Test case 1: Path prefix.
  {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config{};
    TestUtility::loadFromYaml(yaml, proto_config);
    // Don't set path_prefix in proto_config, but pass it to constructor (simulating ext_authz.cc
    // behavior).
    auto config = std::make_shared<ClientConfig>(proto_config, 250, "/prefix", factory_context_);
    auto client = std::make_unique<RawHttpClientImpl>(cm_, config);

    envoy::service::auth::v3::CheckRequest request;
    auto* http_request = request.mutable_attributes()->mutable_request()->mutable_http();
    auto* header_map = http_request->mutable_header_map();
    auto* header = header_map->add_headers();
    header->set_key(":path");
    header->set_raw_value("/original");

    EXPECT_CALL(async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                      const Http::AsyncClient::RequestOptions&) {
          EXPECT_EQ("/prefix/original", message->headers().getPathValue());
          return &async_request_;
        });

    client->check(request_callbacks_, request, parent_span_, stream_info_);

    // Cleanup.
    EXPECT_CALL(request_callbacks_, onComplete_(_));
    client->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                          Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                              {{Http::LowerCaseString(":status"), "200"}})));
  }

  // Test case 2: Path override.
  {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config{};
    TestUtility::loadFromYaml(yaml, proto_config);
    proto_config.mutable_http_service()->set_path_override("/override");
    // Pass empty path_prefix to avoid conflict with path_override.
    auto config = std::make_shared<ClientConfig>(proto_config, 250, "", factory_context_);
    auto client = std::make_unique<RawHttpClientImpl>(cm_, config);

    envoy::service::auth::v3::CheckRequest request;
    auto* http_request = request.mutable_attributes()->mutable_request()->mutable_http();
    auto* header_map = http_request->mutable_header_map();
    auto* header = header_map->add_headers();
    header->set_key(":path");
    header->set_raw_value("/original");

    EXPECT_CALL(async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                      const Http::AsyncClient::RequestOptions&) {
          EXPECT_EQ("/override", message->headers().getPathValue());
          return &async_request_;
        });

    client->check(request_callbacks_, request, parent_span_, stream_info_);

    // Cleanup.
    EXPECT_CALL(request_callbacks_, onComplete_(_));
    client->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                          Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                              {{Http::LowerCaseString(":status"), "200"}})));
  }

  // Test case 3: No transformation.
  {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config{};
    TestUtility::loadFromYaml(yaml, proto_config);
    auto config = std::make_shared<ClientConfig>(proto_config, 250, "", factory_context_);
    auto client = std::make_unique<RawHttpClientImpl>(cm_, config);

    envoy::service::auth::v3::CheckRequest request;
    auto* http_request = request.mutable_attributes()->mutable_request()->mutable_http();
    auto* header_map = http_request->mutable_header_map();
    auto* header = header_map->add_headers();
    header->set_key(":path");
    header->set_raw_value("/original");

    EXPECT_CALL(async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks&,
                      const Http::AsyncClient::RequestOptions&) {
          EXPECT_EQ("/original", message->headers().getPathValue());
          return &async_request_;
        });

    client->check(request_callbacks_, request, parent_span_, stream_info_);

    // Cleanup.
    EXPECT_CALL(request_callbacks_, onComplete_(_));
    client->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                          Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                              {{Http::LowerCaseString(":status"), "200"}})));
  }
}

TEST_F(ExtAuthzHttpClientTest, TestHttpClientResetOnComplete) {
  envoy::service::auth::v3::CheckRequest request;
  client_->check(request_callbacks_, request, parent_span_, stream_info_);

  EXPECT_CALL(request_callbacks_, onComplete_(_)).WillOnce([this](ResponsePtr&) {
    // Synchronously destroy the client while inside onComplete()!
    client_.reset();
  });

  const auto expected_headers = TestCommon::makeHeaderValueOption({{":status", "200", false}});
  auto check_response = TestCommon::makeMessageResponse(expected_headers);

  client_->onSuccess(async_request_, std::move(check_response));
}

TEST_F(ExtAuthzHttpClientTest, EmitClientSpanDefault) {
  EXPECT_TRUE(config_->emitClientSpan());
  EXPECT_TRUE(client_->emitClientSpan());

  envoy::service::auth::v3::CheckRequest request;
  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::nullopt, options.sampled_);
        return &async_request_;
      });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client_->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                         Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                             {{Http::LowerCaseString(":status"), "200"}})));
}

TEST_F(ExtAuthzHttpClientTest, EmitClientSpanDisabled) {
  const std::string yaml = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 0.25s
    emit_client_span: false
  )EOF";
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config{};
  TestUtility::loadFromYaml(yaml, proto_config);
  auto config = std::make_shared<ClientConfig>(proto_config, 250, "/bar", factory_context_);
  EXPECT_FALSE(config->emitClientSpan());

  auto client = std::make_unique<RawHttpClientImpl>(cm_, config);
  EXPECT_FALSE(client->emitClientSpan());

  envoy::service::auth::v3::CheckRequest request;
  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::make_optional(false), options.sampled_);
        return &async_request_;
      });

  client->check(request_callbacks_, request, parent_span_, stream_info_);
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                        Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                            {{Http::LowerCaseString(":status"), "200"}})));
}

TEST_F(ExtAuthzHttpClientTest, SetEmitClientSpan) {
  EXPECT_TRUE(client_->emitClientSpan());
  client_->setEmitClientSpan(false);
  EXPECT_FALSE(client_->emitClientSpan());

  envoy::service::auth::v3::CheckRequest request;
  EXPECT_CALL(async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::make_optional(false), options.sampled_);
        return &async_request_;
      });

  client_->check(request_callbacks_, request, parent_span_, stream_info_);
  EXPECT_CALL(request_callbacks_, onComplete_(_));
  client_->onSuccess(async_request_, std::make_unique<Http::ResponseMessageImpl>(
                                         Http::createHeaderMap<Http::ResponseHeaderMapImpl>(
                                             {{Http::LowerCaseString(":status"), "200"}})));
}

} // namespace
} // namespace ExtAuthz
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
