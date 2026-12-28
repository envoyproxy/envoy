#include "envoy/extensions/filters/http/oauth2/v3/oauth.pb.h"

#include "source/common/common/base64.h"
#include "source/common/crypto/utility.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/oauth2/filter.h"
#include "source/extensions/filters/http/oauth2/oauth_response.pb.h"

#include "test/integration/http_integration.h"

#include "absl/strings/escaping.h"
#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Oauth2 {
namespace {

static const std::string TEST_FLOW_ID = "8c18b8fcf575b593";
static const std::string TEST_STATE_CSRF_TOKEN =
    "8c18b8fcf575b593.qE67JkhE3H/0rpNYWCkQXX65Yzk5gEe7uETE3m8tylY=";
// {"url":"http://traffic.example.com/not/_oauth","csrf_token":"${extracted}","flow_id":"${extracted}"}
static const std::string TEST_ENCODED_STATE =
    "eyJ1cmwiOiJodHRwOi8vdHJhZmZpYy5leGFtcGxlLmNvbS9ub3QvX29hdXRoIiwiY3NyZl90b2tlbiI6IjhjMThiOGZjZj"
    "U3NWI1OTMucUU2N0praEUzSC8wcnBOWVdDa1FYWDY1WXprNWdFZTd1RVRFM204dHlsWT0iLCJmbG93X2lkIjoiOGMxOGI4"
    "ZmNmNTc1YjU5MyJ9";
static const std::string TEST_STATE_CSRF_TOKEN_1 =
    "8c18b8fcf575b593.ZpkXMDNFiinkL87AoSDONKulBruOpaIiSAd7CNkgOEo=";
// {"url":"http://traffic.example.com/not/_oauth","csrf_token":"${extracted}}","flow_id":"${extracted}"}
static const std::string TEST_ENCODED_STATE_1 =
    "eyJ1cmwiOiJodHRwOi8vdHJhZmZpYy5leGFtcGxlLmNvbS9ub3QvX29hdXRoIiwiY3NyZl90b2tlbiI6IjhjMThiOGZjZj"
    "U3NWI1OTMuWnBrWE1ETkZpaW5rTDg3QW9TRE9OS3VsQnJ1T3BhSWlTQWQ3Q05rZ09Fbz0iLCJmbG93X2lkIjoiOGMxOGI4"
    "ZmNmNTc1YjU5MyJ9";
static const std::string TEST_ENCRYPTED_CODE_VERIFIER =
    "Fc1bBwAAAAAVzVsHAAAAACcWO_WnprqLTdaCdFE7rj83_Jej1OihEIfOcQJFRCQZirutZ-XL7LK2G2KgRnVCCA";
static const std::string TEST_ENCRYPTED_CODE_VERIFIER_1 =
    "Fc1bBwAAAAAVzVsHAAAAANRgXgBre6UErcWdPGZOl-o0px-SribGBqMNhaB6Smp-pjDSB20RXanapU6gVN4E1A";
static const std::string TEST_ENCRYPTED_ACCESS_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAALw-JhWF2XQOvdUKxWoMN1w"; // "bar"
static const std::string TEST_ENCRYPTED_REFRESH_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAAM9NnfacsjScJzcyWlSKX6E"; // "foo"

// AES-256-GCM ciphertext of "code_verifier_value" under SHA256("hmac_secret") with a 12-byte
// zero IV. Decodes to IV(12) + ciphertext(19) + tag(16) = 47 bytes, with the "gcm." marker
// prepended. The IV is fixed to keep this fixture stable; the production encrypt() uses a
// random IV. Used by the post-migration ACCEPT test below, which needs a known-GCM code_verifier
// that survives oauth2_legacy_cbc_decrypt_compat=false.
static const std::string TEST_GCM_ENCRYPTED_CODE_VERIFIER =
    "gcm.AAAAAAAAAAAAAAAAGDzCoJmol66Bvqi8bjC73EVj0ka7fIueOPwd-A7FVcr1h_k";

// OauthIntegrationTest is parameterized on the existing (IpVersion, gRPC client type) pair plus
// a third dimension: whether envoy.reloadable_features.oauth2_use_gcm_encryption is enabled.
// The flag is applied as a runtime override in initialize() so that every TEST_P defined on
// this fixture is exercised once with the filter emitting legacy AES-256-CBC cookies (the
// default) and once with it emitting AES-256-GCM cookies (the post-CVE-2026-47775 cipher).
class OauthIntegrationTest : public HttpIntegrationTest,
                             public Grpc::BaseGrpcClientIntegrationParamTest,
                             public testing::TestWithParam<
                                 std::tuple<Network::Address::IpVersion, Grpc::ClientType, bool>> {
public:
  OauthIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, Network::Address::IpVersion::v4) {
    skip_tag_extraction_rule_check_ = true;
    enableHalfClose(true);
  }

  Network::Address::IpVersion ipVersion() const override { return std::get<0>(GetParam()); }
  Grpc::ClientType clientType() const override { return std::get<1>(GetParam()); }
  bool useGcm() const { return std::get<2>(GetParam()); }

  static std::string oauthIntegrationParamsToString(
      const testing::TestParamInfo<std::tuple<Network::Address::IpVersion, Grpc::ClientType, bool>>&
          info) {
    return fmt::format("{}_{}_{}", TestUtility::ipVersionToString(std::get<0>(info.param)),
                       std::get<1>(info.param) == Grpc::ClientType::GoogleGrpc ? "GoogleGrpc"
                                                                               : "EnvoyGrpc",
                       std::get<2>(info.param) ? "GcmEncryption" : "CbcEncryption");
  }

  envoy::service::discovery::v3::DiscoveryResponse genericSecretResponse(absl::string_view name,
                                                                         absl::string_view value) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(std::string(name));
    secret.mutable_generic_secret()->mutable_secret()->set_inline_string(std::string(value));

    envoy::service::discovery::v3::DiscoveryResponse response_pb;
    std::ignore = response_pb.add_resources()->PackFrom(secret);
    response_pb.set_type_url(
        envoy::extensions::transport_sockets::tls::v3::Secret::descriptor()->name());
    return response_pb;
  }

  void createLdsStream() {
    AssertionResult result =
        fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, lds_connection_);
    EXPECT_TRUE(result);

    auto result2 = lds_connection_->waitForNewStream(*dispatcher_, lds_stream_);
    EXPECT_TRUE(result2);
    lds_stream_->startGrpcStream();
    ASSERT_NE(nullptr, lds_stream_);
  }

  void sendLdsResponse(const std::vector<envoy::config::listener::v3::Listener>& listener_configs,
                       const std::string& version) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_type_url(Config::TestTypeUrl::get().Listener);
    for (const auto& listener_config : listener_configs) {
      std::ignore = response.add_resources()->PackFrom(listener_config);
    }
    ASSERT_NE(nullptr, lds_stream_);
    lds_stream_->sendGrpcMessage(response);
  }
  FakeUpstream& getLdsFakeUpstream() const { return *fake_upstreams_[1]; }

  void sendLdsResponse(const std::vector<std::string>& listener_configs,
                       const std::string& version) {
    std::vector<envoy::config::listener::v3::Listener> proto_configs;
    proto_configs.reserve(listener_configs.size());
    for (const auto& listener_blob : listener_configs) {
      proto_configs.emplace_back(
          TestUtility::parseYaml<envoy::config::listener::v3::Listener>(listener_blob));
    }
    sendLdsResponse(proto_configs, version);
  }

  void setUpGrpcLds() {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      listener_config_.Swap(bootstrap.mutable_static_resources()->mutable_listeners(0));
      listener_config_.set_name(listener_name_);
      bootstrap.mutable_static_resources()->mutable_listeners()->Clear();
      auto* lds_config_source = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
      lds_config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* lds_api_config_source = lds_config_source->mutable_api_config_source();
      lds_api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
      lds_api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
      envoy::config::core::v3::GrpcService* grpc_service =
          lds_api_config_source->add_grpc_services();
      setGrpcService(*grpc_service, "lds_cluster", getLdsFakeUpstream().localAddress());
    });
  }

  void waitForLdsAck() {
    envoy::service::discovery::v3::DiscoveryRequest sotw_request;
    EXPECT_TRUE(lds_stream_->waitForGrpcMessage(*dispatcher_, sotw_request));
    EXPECT_EQ(sotw_request.version_info(), "");
    EXPECT_TRUE(lds_stream_->waitForGrpcMessage(*dispatcher_, sotw_request));
    EXPECT_EQ(sotw_request.version_info(), "initial");

    EXPECT_EQ((*test_server_.get()).server().initManager().state(),
              Init::Manager::State::Initialized);
  }

  void initialize() override {
    use_lds_ = false; // required for grpc lds
    setUpstreamProtocol(Http::CodecType::HTTP2);
    if (useGcm()) {
      config_helper_.addRuntimeOverride("envoy.reloadable_features.oauth2_use_gcm_encryption",
                                        "true");
    }
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Add the static cluster to serve LDS.
      auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      lds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      lds_cluster->set_name("lds_cluster");
      ConfigHelper::setHttp2(*lds_cluster);

      // Add the static cluster to serve RDS.
      auto* rds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      rds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      rds_cluster->set_name("rds_cluster");
      ConfigHelper::setHttp2(*rds_cluster);
    });

    TestEnvironment::writeStringToFileForTest("token_secret.yaml", R"EOF(
resources:
  - "@type": "type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret"
    name: token
    generic_secret:
      secret:
        inline_string: "token_secret")EOF",
                                              false);

    TestEnvironment::writeStringToFileForTest("token_secret_1.yaml", R"EOF(
resources:
  - "@type": "type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret"
    name: token
    generic_secret:
      secret:
        inline_string: "token_secret_1")EOF",
                                              false);

    TestEnvironment::writeStringToFileForTest("hmac_secret.yaml", R"EOF(
resources:
  - "@type": "type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret"
    name: hmac
    generic_secret:
      secret:
        inline_string: "hmac_secret")EOF",
                                              false);

    TestEnvironment::writeStringToFileForTest("hmac_secret_1.yaml", R"EOF(
resources:
  - "@type": "type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret"
    name: hmac
    generic_secret:
      secret:
        inline_string: "hmac_secret_1")EOF",
                                              false);

    setOauthConfig();

    // Add the OAuth cluster.
    config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_static_resources()->add_clusters() =
          config_helper_.buildStaticCluster("oauth", 0, "127.0.0.1");
    });

    setUpstreamCount(2);
    setUpGrpcLds();
    HttpIntegrationTest::initialize();
    waitForLdsAck();
    registerTestServerPorts({"http"});
  }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    // Create the LDS upstream (fake_upstreams_[1]).
    addFakeUpstream(Http::CodecType::HTTP2);
    // Create the RDS upstream (fake_upstreams_[2]).
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  void cleanup() {
    codec_client_->close();
    if (fake_oauth2_connection_ != nullptr) {
      AssertionResult result = fake_oauth2_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = fake_oauth2_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
    }
    if (lds_connection_ != nullptr) {
      AssertionResult result = lds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = lds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
    }
    if (fake_upstream_connection_ != nullptr) {
      AssertionResult result = fake_upstream_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = fake_upstream_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
    }
  }

  virtual void setOauthConfig() {
    // This config is same as when the 'auth_type: "URL_ENCODED_BODY"' is set as it's the default
    // value
    config_helper_.prependFilter(TestEnvironment::substitute(R"EOF(
name: oauth
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.oauth2.v3.OAuth2
  config:
    token_endpoint:
      cluster: oauth
      uri: oauth.com/token
      timeout: 3s
    retry_policy:
      retry_back_off:
        base_interval: 1s
        max_interval: 10s
      num_retries: 5
    authorization_endpoint: https://oauth.com/oauth/authorize/
    redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
    redirect_path_matcher:
      path:
        exact: /callback
    signout_path:
      path:
        exact: /signout
    credentials:
      client_id: foo
      token_secret:
        name: token
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/token_secret.yaml"
      hmac_secret:
        name: hmac
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/hmac_secret.yaml"
    auth_scopes:
    - user
    - openid
    - email
    resources:
    - oauth2-resource
    - http://example.com
    - https://example.com
)EOF"));
  }

  bool validateHmac(const Http::ResponseHeaderMap& headers, absl::string_view host,
                    absl::string_view hmac_secret) {
    std::string expires =
        Http::Utility::parseSetCookieValue(headers, default_cookie_names_.oauth_expires_);
    std::string token =
        Http::Utility::parseSetCookieValue(headers, default_cookie_names_.bearer_token_);
    std::string hmac =
        Http::Utility::parseSetCookieValue(headers, default_cookie_names_.oauth_hmac_);
    std::string refreshToken =
        Http::Utility::parseSetCookieValue(headers, default_cookie_names_.refresh_token_);

    Http::TestRequestHeaderMapImpl validate_headers{{":authority", std::string(host)}};

    validate_headers.addReferenceKey(Http::Headers::get().Cookie,
                                     absl::StrCat(default_cookie_names_.oauth_hmac_, "=", hmac));
    validate_headers.addReferenceKey(
        Http::Headers::get().Cookie,
        absl::StrCat(default_cookie_names_.oauth_expires_, "=", expires));
    validate_headers.addReferenceKey(Http::Headers::get().Cookie,
                                     absl::StrCat(default_cookie_names_.bearer_token_, "=",
                                                  decrypt(token, hmac_secret).plaintext));

    validate_headers.addReferenceKey(Http::Headers::get().Cookie,
                                     absl::StrCat(default_cookie_names_.refresh_token_, "=",
                                                  decrypt(refreshToken, hmac_secret).plaintext));

    OAuth2CookieValidator validator{api_->timeSource(), default_cookie_names_, ""};
    validator.setParams(validate_headers, std::string(hmac_secret));
    return validator.isValid();
  }

  virtual void checkClientSecretInRequest(absl::string_view token_secret) {
    const auto query_parameters = Http::Utility::QueryParamsMulti::parseParameters(
        oauth2_request_->body().toString(), 0, true);
    last_oauth2_request_scope_ = query_parameters.getFirstValue("scope");
    auto secret = query_parameters.getFirstValue("client_secret");

    ASSERT_TRUE(secret.has_value());
    EXPECT_EQ(secret.value(), token_secret);
  }

  void waitForOAuth2Response(absl::string_view token_secret, bool expect_failure = false) {
    std::chrono::milliseconds timeout =
        expect_failure ? std::chrono::milliseconds(1) : std::chrono::milliseconds(500);

    AssertionResult result = fake_upstreams_.back()->waitForHttpConnection(
        *dispatcher_, fake_oauth2_connection_, timeout);

    if (expect_failure) {
      // Assert that the connection failed, as expected
      ASSERT_FALSE(result) << "Expected failure in connection, but it succeeded.";
      return;
    }

    RELEASE_ASSERT(result, result.message());
    result = fake_oauth2_connection_->waitForNewStream(*dispatcher_, oauth2_request_);
    RELEASE_ASSERT(result, result.message());
    result = oauth2_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());

    ASSERT_TRUE(oauth2_request_->waitForHeadersComplete());

    checkClientSecretInRequest(token_secret);

    oauth2_request_->encodeHeaders(
        Http::TestResponseHeaderMapImpl{{":status", "200"}, {"content-type", "application/json"}},
        false);

    envoy::extensions::http_filters::oauth2::OAuthResponse oauth_response;
    oauth_response.mutable_access_token()->set_value(access_token_value_);
    oauth_response.mutable_refresh_token()->set_value("foo");
    oauth_response.mutable_expires_in()->set_value(DateUtil::nowToSeconds(api_->timeSource()) + 10);

    Buffer::OwnedImpl buffer(MessageUtil::getJsonStringFromMessageOrError(oauth_response));
    oauth2_request_->encodeData(buffer, true);
  }

  void doAuthenticationFlow(absl::string_view token_secret, absl::string_view hmac_secret,
                            absl::string_view csrf_token, absl::string_view state,
                            absl::string_view code_verifier) {
    codec_client_ = makeHttpConnection(lookupPort("http"));

    Http::TestRequestHeaderMapImpl headers{
        {":method", "GET"},
        {":path", absl::StrCat("/callback?code=foo&state=", state)},
        {":scheme", "http"},
        {"x-forwarded-proto", "http"},
        {":authority", "authority"},
        {"authority", "Bearer token"},
        {"cookie",
         absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=", csrf_token)},
        {"cookie", absl::StrCat(default_cookie_names_.code_verifier_, ".", TEST_FLOW_ID, "=",
                                code_verifier)}};

    auto encoder_decoder = codec_client_->startRequest(headers);
    request_encoder_ = &encoder_decoder.first;
    auto response = std::move(encoder_decoder.second);

    waitForOAuth2Response(token_secret);

    // We should get an immediate redirect back.
    response->waitForHeaders();

    EXPECT_TRUE(
        validateHmac(response->headers(), headers.Host()->value().getStringView(), hmac_secret));

    EXPECT_EQ("302", response->headers().getStatusValue());
    std::string hmac =
        Http::Utility::parseSetCookieValue(response->headers(), default_cookie_names_.oauth_hmac_);
    std::string oauth_expires = Http::Utility::parseSetCookieValue(
        response->headers(), default_cookie_names_.oauth_expires_);
    std::string bearer_token = Http::Utility::parseSetCookieValue(
        response->headers(), default_cookie_names_.bearer_token_);
    std::string refresh_token = Http::Utility::parseSetCookieValue(
        response->headers(), default_cookie_names_.refresh_token_);

    RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
    cleanup();

    // Now try sending the cookies back
    codec_client_ = makeHttpConnection(lookupPort("http"));
    Http::TestRequestHeaderMapImpl headersWithCookie{
        {":method", "GET"},
        {":path", absl::StrCat("/callback?code=foo&state=", state)},
        {":scheme", "http"},
        {"x-forwarded-proto", "http"},
        {":authority", "authority"},
        {"authority", "Bearer token"},
        {"cookie", absl::StrCat(default_cookie_names_.oauth_hmac_, "=", hmac)},
        {"cookie", absl::StrCat(default_cookie_names_.oauth_expires_, "=", oauth_expires)},
        {"cookie",
         absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=", csrf_token)},
        {"cookie", absl::StrCat(default_cookie_names_.bearer_token_, "=", bearer_token)},
        {"cookie", absl::StrCat(default_cookie_names_.refresh_token_, "=", refresh_token)},
    };

    auto encoder_decoder2 = codec_client_->startRequest(headersWithCookie, true);
    response = std::move(encoder_decoder2.second);
    response->waitForHeaders();
    EXPECT_EQ("302", response->headers().getStatusValue());
    EXPECT_EQ("http://traffic.example.com/not/_oauth",
              response->headers().Location()->value().getStringView());
    RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
    cleanup();
  }

  void doRefreshTokenFlow(absl::string_view token_secret, absl::string_view hmac_secret,
                          bool expect_failure = false) {
    codec_client_ = makeHttpConnection(lookupPort("http"));

    Http::TestRequestHeaderMapImpl headers{
        {":method", "GET"},
        {":path", "/request1"},
        {":scheme", "http"},
        {"x-forwarded-proto", "http"},
        {":authority", "authority"},
        {"Cookie", "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
                       ";BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
        {":authority", "authority"},
        {"authority", "Bearer token"}};

    auto encoder_decoder = codec_client_->startRequest(headers);
    request_encoder_ = &encoder_decoder.first;
    auto response = std::move(encoder_decoder.second);

    waitForOAuth2Response(token_secret, expect_failure);
    if (expect_failure) {
      EXPECT_TRUE(response->waitForEndStream());
      cleanup();
      return;
    }

    AssertionResult result =
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
    RELEASE_ASSERT(result, result.message());

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
    upstream_request_->encodeData(response_size_, true);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());

    EXPECT_TRUE(
        validateHmac(response->headers(), headers.Host()->value().getStringView(), hmac_secret));

    EXPECT_EQ("200", response->headers().getStatusValue());
    EXPECT_EQ(response_size_, response->body().size());

    cleanup();
  }

  // The access token the fake authorization server returns.
  std::string access_token_value_{"bar"};
  // The `scope` parameter of the last token endpoint request, if any.
  std::optional<std::string> last_oauth2_request_scope_;

  const CookieNames default_cookie_names_{"BearerToken",  "OauthHMAC",  "OauthExpires", "IdToken",
                                          "RefreshToken", "OauthNonce", "CodeVerifier"};
  envoy::config::listener::v3::Listener listener_config_;
  std::string listener_name_{"http"};
  FakeHttpConnectionPtr lds_connection_;
  FakeStreamPtr lds_stream_;
  const uint64_t response_size_ = 512;

  FakeHttpConnectionPtr fake_oauth2_connection_;
  FakeStreamPtr oauth2_request_;
};

// Cross-product of the regular gRPC integration params with both values of
// envoy.reloadable_features.oauth2_use_gcm_encryption so every TEST_P below runs once under each
// cipher mode.
#define GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG                                               \
  testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),                     \
                   testing::ValuesIn(TestEnvironment::getsGrpcVersionsForTest()), testing::Bool())

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

// Regular request gets redirected to the login page.
TEST_P(OauthIntegrationTest, UnauthenticatedFlow) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                         {":path", "/lua/per/route/default"},
                                         {":scheme", "http"},
                                         {":authority", "authority"}};
  auto encoder_decoder = codec_client_->startRequest(headers);

  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  // We should get an immediate redirect back.
  response->waitForHeaders();
  EXPECT_EQ("302", response->headers().getStatusValue());

  cleanup();
}

TEST_P(OauthIntegrationTest, AuthenticationFlow) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };

  initialize();

  // 1. Do one authentication flow.
  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);

  // 2. Reload secrets.
  EXPECT_EQ(test_server_->counter("sds.token.update_success")->value(), 1);
  EXPECT_EQ(test_server_->counter("sds.hmac.update_success")->value(), 1);
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("token_secret_1.yaml"),
                              TestEnvironment::temporaryPath("token_secret.yaml"));
  test_server_->waitForCounter("sds.token.update_success", Eq(2), std::chrono::milliseconds(5000));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("hmac_secret_1.yaml"),
                              TestEnvironment::temporaryPath("hmac_secret.yaml"));
  test_server_->waitForCounter("sds.hmac.update_success", Eq(2), std::chrono::milliseconds(5000));
  // 3. Do another one authentication flow.
  doAuthenticationFlow("token_secret_1", "hmac_secret_1", TEST_STATE_CSRF_TOKEN_1,
                       TEST_ENCODED_STATE_1, TEST_ENCRYPTED_CODE_VERIFIER_1);
}

TEST_P(OauthIntegrationTest, RefreshTokenFlow) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };

  initialize();

  // 1. Do one authentication flow.
  doRefreshTokenFlow("token_secret", "hmac_secret");
  // By default the refresh request carries no `scope`.
  EXPECT_FALSE(last_oauth2_request_scope_.has_value());

  // 2. Reload secrets.
  EXPECT_EQ(test_server_->counter("sds.token.update_success")->value(), 1);
  EXPECT_EQ(test_server_->counter("sds.hmac.update_success")->value(), 1);
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("token_secret_1.yaml"),
                              TestEnvironment::temporaryPath("token_secret.yaml"));
  test_server_->waitForCounter("sds.token.update_success", Eq(2), std::chrono::milliseconds(5000));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("hmac_secret_1.yaml"),
                              TestEnvironment::temporaryPath("hmac_secret.yaml"));
  test_server_->waitForCounter("sds.hmac.update_success", Eq(2), std::chrono::milliseconds(5000));
  // 3. Do another one refresh token flow.
  doRefreshTokenFlow("token_secret_1", "hmac_secret_1");
}

class OauthClientAssertionIntegrationTest : public OauthIntegrationTest {
public:
  void setOauthConfig() override {
    OauthIntegrationTest::setOauthConfig();
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* filter = hcm.mutable_http_filters(0);
          envoy::extensions::filters::http::oauth2::v3::OAuth2 oauth2;
          ASSERT_TRUE(filter->typed_config().UnpackTo(&oauth2));
          oauth2.mutable_config()->set_auth_type(
              envoy::extensions::filters::http::oauth2::v3::OAuth2Config::CLIENT_ASSERTION);
          std::ignore = filter->mutable_typed_config()->PackFrom(oauth2);
        });
  }

  void checkClientSecretInRequest(absl::string_view assertion) override {
    const auto params = Http::Utility::QueryParamsMulti::parseParameters(
        oauth2_request_->body().toString(), 0, true);
    EXPECT_EQ("foo", params.getFirstValue("client_id").value_or(""));
    EXPECT_EQ(assertion, params.getFirstValue("client_assertion").value_or(""));
    EXPECT_EQ("urn:ietf:params:oauth:client-assertion-type:jwt-bearer",
              params.getFirstValue("client_assertion_type").value_or(""));
    EXPECT_FALSE(params.getFirstValue("client_secret").has_value());
    EXPECT_TRUE(oauth2_request_->headers().get(Http::CustomHeaders::get().Authorization).empty());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthClientAssertionIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

TEST_P(OauthClientAssertionIntegrationTest, AuthenticationAndRefreshUseRotatedAssertion) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);

  TestEnvironment::renameFile(TestEnvironment::temporaryPath("token_secret_1.yaml"),
                              TestEnvironment::temporaryPath("token_secret.yaml"));
  test_server_->waitForCounter("sds.token.update_success", Eq(2), std::chrono::milliseconds(5000));

  doRefreshTokenFlow("token_secret_1", "hmac_secret");
}

// Verify the behavior when the callback param is missing the state query param.
TEST_P(OauthIntegrationTest, MissingStateParam) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {":path", "/callback"}, {":scheme", "http"}, {":authority", "authority"}};
  auto encoder_decoder = codec_client_->startRequest(headers);

  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  // We should get a 401 back since the request looked like a redirect request but did not
  // contain the state param.
  response->waitForHeaders();
  EXPECT_EQ("401", response->headers().getStatusValue());

  cleanup();
}

// Regression test for issue #22678 where (incorrectly) using the server's init manager (which was
// already in an initialized state) in the secret manager to add an init target led to an assertion
// failure ("trying to add target to already initialized manager").
TEST_P(OauthIntegrationTest, LoadListenerAfterServerIsInitialized) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    envoy::config::listener::v3::Listener listener =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(R"EOF(
      name: fake_listener
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 0
      filter_chains:
        - filters:
          - name: envoy.filters.network.http_connection_manager
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
              codec_type: HTTP2
              stat_prefix: config_test
              route_config:
                name: route_config_0
                virtual_hosts:
                  - name: integration
                    domains:
                      - "*"
                    routes:
                      - match:
                          prefix: /
                        route:
                          cluster: cluster_0
              http_filters:
                - name: envoy.filters.http.router
                  typed_config:
                    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
        )EOF");

    // dummy listener is being sent so that lds api gets marked as ready, which
    // leads to the server's init manager reaching initialized state
    sendLdsResponse({listener}, "initial");
  };

  initialize();

  // add listener with oauth2 filter and sds configs
  sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "delayed");
  test_server_->waitForCounter("listener_manager.lds.update_success", Ge(2));
  test_server_->waitForGauge("listener_manager.total_listeners_warming", Eq(0));

  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);
  if (lds_connection_ != nullptr) {
    AssertionResult result = lds_connection_->close();
    RELEASE_ASSERT(result, result.message());
    result = lds_connection_->waitForDisconnect();
    RELEASE_ASSERT(result, result.message());
    lds_connection_.reset();
  }
}

class OauthIntegrationTestWithBasicAuth : public OauthIntegrationTest {
  void setOauthConfig() override {
    config_helper_.prependFilter(TestEnvironment::substitute(R"EOF(
name: oauth
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.oauth2.v3.OAuth2
  config:
    token_endpoint:
      cluster: oauth
      uri: oauth.com/token
      timeout: 3s
    authorization_endpoint: https://oauth.com/oauth/authorize/
    redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
    redirect_path_matcher:
      path:
        exact: /callback
    signout_path:
      path:
        exact: /signout
    credentials:
      client_id: foo
      token_secret:
        name: token
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/token_secret.yaml"
      hmac_secret:
        name: hmac
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/hmac_secret.yaml"
    auth_scopes:
    - user
    - openid
    - email
    resources:
    - oauth2-resource
    - http://example.com
    - https://example.com
    auth_type: "BASIC_AUTH"
)EOF"));
  }

  void checkClientSecretInRequest(absl::string_view token_secret) override {
    EXPECT_FALSE(oauth2_request_->headers().get(Http::CustomHeaders::get().Authorization).empty());
    const std::string basic_auth_token = absl::StrCat("foo:", token_secret);
    const std::string encoded_token =
        Base64::encode(basic_auth_token.data(), basic_auth_token.size());
    const auto token_secret_expected = absl::StrCat("Basic ", encoded_token);
    EXPECT_EQ(token_secret_expected, oauth2_request_->headers()
                                         .get(Http::CustomHeaders::get().Authorization)[0]
                                         ->value()
                                         .getStringView());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthIntegrationTestWithBasicAuth,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

// Do OAuth flow with Basic auth header in access token request.
TEST_P(OauthIntegrationTestWithBasicAuth, AuthenticationFlow) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();
  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);
}

class OauthIntegrationTestSendScopesOnRefresh : public OauthIntegrationTest {
  void setOauthConfig() override {
    config_helper_.prependFilter(TestEnvironment::substitute(R"EOF(
name: oauth
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.oauth2.v3.OAuth2
  config:
    token_endpoint:
      cluster: oauth
      uri: oauth.com/token
      timeout: 3s
    authorization_endpoint: https://oauth.com/oauth/authorize/
    redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
    redirect_path_matcher:
      path:
        exact: /callback
    signout_path:
      path:
        exact: /signout
    credentials:
      client_id: foo
      token_secret:
        name: token
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/token_secret.yaml"
      hmac_secret:
        name: hmac
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/hmac_secret.yaml"
    auth_scopes:
    - user
    - openid
    - email
    send_scopes_on_refresh: true
)EOF"));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthIntegrationTestSendScopesOnRefresh,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

// With send_scopes_on_refresh, the refresh request to the token endpoint carries the configured
// auth_scopes as a space-separated `scope` parameter.
TEST_P(OauthIntegrationTestSendScopesOnRefresh, RefreshTokenFlowSendsScopes) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();
  doRefreshTokenFlow("token_secret", "hmac_secret");
  EXPECT_EQ(last_oauth2_request_scope_, std::optional<std::string>("user openid email"));
}

class OauthUseRefreshTokenDisabled : public OauthIntegrationTest {
  void setOauthConfig() override {
    config_helper_.prependFilter(TestEnvironment::substitute(R"EOF(
name: oauth
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.oauth2.v3.OAuth2
  config:
    token_endpoint:
      cluster: oauth
      uri: oauth.com/token
      timeout: 3s
    retry_policy:
      retry_back_off:
        base_interval: 1s
        max_interval: 10s
      num_retries: 5
    authorization_endpoint: https://oauth.com/oauth/authorize/
    redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
    redirect_path_matcher:
      path:
        exact: /callback
    signout_path:
      path:
        exact: /signout
    credentials:
      client_id: foo
      token_secret:
        name: token
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/token_secret.yaml"
      hmac_secret:
        name: hmac
        sds_config:
          path_config_source:
            path: "{{ test_tmpdir }}/hmac_secret.yaml"
    use_refresh_token: false
    auth_scopes:
    - user
    - openid
    - email
    resources:
    - oauth2-resource
    - http://example.com
    - https://example.com
)EOF"));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthUseRefreshTokenDisabled,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

TEST_P(OauthUseRefreshTokenDisabled, FailRefreshTokenFlow) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };

  initialize();

  // 1. Do one authentication flow.
  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);

  // 2. Reload secrets.
  EXPECT_EQ(test_server_->counter("sds.token.update_success")->value(), 1);
  EXPECT_EQ(test_server_->counter("sds.hmac.update_success")->value(), 1);
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("token_secret_1.yaml"),
                              TestEnvironment::temporaryPath("token_secret.yaml"));
  test_server_->waitForCounter("sds.token.update_success", Eq(2), std::chrono::milliseconds(5000));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("hmac_secret_1.yaml"),
                              TestEnvironment::temporaryPath("hmac_secret.yaml"));
  test_server_->waitForCounter("sds.hmac.update_success", Eq(2), std::chrono::milliseconds(5000));
  // 3. Do one refresh token flow. This should fail.
  doRefreshTokenFlow("token_secret_1", "hmac_secret_1", /* expect_failure */ true);
}

// After an hmac secret change, a request should cause a re-authorization, but not an auth failure
TEST_P(OauthIntegrationTest, HmacChangeCausesReauth) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };

  initialize();

  // 1. First perform a complete OAuth flow to get valid cookies
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", absl::StrCat("/callback?code=foo&state=", TEST_ENCODED_STATE)},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"},
      {"authority", "Bearer token"},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=",
                              TEST_STATE_CSRF_TOKEN)},
      {"cookie", absl::StrCat(default_cookie_names_.code_verifier_, ".", TEST_FLOW_ID, "=",
                              TEST_ENCRYPTED_CODE_VERIFIER)}};

  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  waitForOAuth2Response("token_secret");

  // Get the redirect response with the cookies
  response->waitForHeaders();

  // Save all the cookies for later use
  std::string hmac =
      Http::Utility::parseSetCookieValue(response->headers(), default_cookie_names_.oauth_hmac_);
  std::string oauth_expires =
      Http::Utility::parseSetCookieValue(response->headers(), default_cookie_names_.oauth_expires_);
  std::string bearer_token =
      Http::Utility::parseSetCookieValue(response->headers(), default_cookie_names_.bearer_token_);
  std::string refresh_token =
      Http::Utility::parseSetCookieValue(response->headers(), default_cookie_names_.refresh_token_);

  EXPECT_FALSE(hmac.empty());
  EXPECT_FALSE(oauth_expires.empty());
  EXPECT_FALSE(bearer_token.empty());
  EXPECT_FALSE(refresh_token.empty());

  // Verify cookies work with current HMAC secret
  EXPECT_TRUE(validateHmac(response->headers(), "authority", "hmac_secret"));

  RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
  cleanup();

  // 2. Reload only the HMAC secret
  EXPECT_EQ(test_server_->counter("sds.hmac.update_success")->value(), 1);
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("hmac_secret_1.yaml"),
                              TestEnvironment::temporaryPath("hmac_secret.yaml"));
  test_server_->waitForCounter("sds.hmac.update_success", Eq(2), std::chrono::milliseconds(5000));

  // 3. Make another request with the saved cookies after HMAC secret was changed
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestRequestHeaderMapImpl headers_with_cookies{
      {":method", "GET"},
      {":path", "/request1"},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_hmac_, "=", hmac)},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_expires_, "=", oauth_expires)},
      {"cookie", absl::StrCat(default_cookie_names_.bearer_token_, "=", bearer_token)},
      {"cookie", absl::StrCat(default_cookie_names_.refresh_token_, "=", refresh_token)},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=",
                              TEST_STATE_CSRF_TOKEN)}};

  auto encoder_decoder2 = codec_client_->startRequest(headers_with_cookies);
  request_encoder_ = &encoder_decoder2.first;
  auto response2 = std::move(encoder_decoder2.second);

  // Should get a 302 back since the HMAC secret was changed
  response2->waitForHeaders();
  EXPECT_EQ("302", response2->headers().getStatusValue());

  RELEASE_ASSERT(response2->waitForEndStream(), "unexpected timeout");
  cleanup();
}

// Post-migration config (oauth2_use_gcm_encryption=true and
// oauth2_legacy_cbc_decrypt_compat=false): a legacy AES-256-CBC code_verifier cookie must NOT
// be accepted — the filter should fail to decrypt and respond 401. This is the integration-level
// proof that CVE-2026-47775 is fully closed once operators have flipped both flags.
class OauthPostMigrationIntegrationTest : public OauthIntegrationTest {
public:
  void initialize() override {
    config_helper_.addRuntimeOverride("envoy.reloadable_features.oauth2_use_gcm_encryption",
                                      "true");
    config_helper_.addRuntimeOverride("envoy.reloadable_features.oauth2_legacy_cbc_decrypt_compat",
                                      "false");
    OauthIntegrationTest::initialize();
  }
};

// The post-migration subclass forces both flags via addRuntimeOverride, so the gcm tuple
// dimension is fixed at true here — running it with both bool values would just duplicate the
// test with identical effective behaviour.
INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndGrpcTypes, OauthPostMigrationIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::ValuesIn(TestEnvironment::getsGrpcVersionsForTest()),
                     testing::Values(true)),
    OauthIntegrationTest::oauthIntegrationParamsToString);

TEST_P(OauthPostMigrationIntegrationTest, LegacyCbcCodeVerifierRejected) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", absl::StrCat("/callback?code=foo&state=", TEST_ENCODED_STATE)},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=",
                              TEST_STATE_CSRF_TOKEN)},
      {"cookie", absl::StrCat(default_cookie_names_.code_verifier_, ".", TEST_FLOW_ID, "=",
                              TEST_ENCRYPTED_CODE_VERIFIER)}};
  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  response->waitForHeaders();
  EXPECT_EQ("401", response->headers().getStatusValue());
  RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
  cleanup();
}

// Symmetric positive test for the post-migration config (use_gcm=true, compat=false): a
// "gcm."-prefixed code_verifier cookie must be accepted via the unconditional GCM decrypt
// path and drive the full callback flow to a 302. This is what should happen after the
// migration window has elapsed and all in-flight cookies are GCM.
TEST_P(OauthPostMigrationIntegrationTest, GcmCodeVerifierAccepted) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_GCM_ENCRYPTED_CODE_VERIFIER);
}

// Default config (oauth2_use_gcm_encryption=false, oauth2_legacy_cbc_decrypt_compat=true): a
// legacy AES-256-CBC code_verifier cookie must be accepted via the CBC fallback so that
// rolling-upgrade sessions established on older instances continue to work.
TEST_P(OauthIntegrationTest, LegacyCbcCodeVerifierAcceptedByDefault) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  // doAuthenticationFlow drives the full callback flow: the filter must decrypt this cookie,
  // exchange it at the OAuth2 token endpoint, and produce the 302 with the session cookies.
  // Passing a CBC ciphertext here proves the default-on compat fallback succeeds end-to-end.
  doAuthenticationFlow("token_secret", "hmac_secret", TEST_STATE_CSRF_TOKEN, TEST_ENCODED_STATE,
                       TEST_ENCRYPTED_CODE_VERIFIER);
}

class OauthChunkedCookieIntegrationTest : public OauthIntegrationTest {
public:
  void setOauthConfig() override {
    OauthIntegrationTest::setOauthConfig();
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* filter = hcm.mutable_http_filters(0);
          envoy::extensions::filters::http::oauth2::v3::OAuth2 oauth2;
          ASSERT_TRUE(filter->typed_config().UnpackTo(&oauth2));
          oauth2.mutable_config()->mutable_token_cookie_chunking();
          std::ignore = filter->mutable_typed_config()->PackFrom(oauth2);
        });
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes, OauthChunkedCookieIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

// A token too large for one cookie is chunked at login, and the chunks the browser sends back are
// rejoined into a session that passes HMAC validation.
TEST_P(OauthChunkedCookieIntegrationTest, LargeAccessTokenIsChunkedAndRejoined) {
  access_token_value_ = std::string(6000, 'a');
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", absl::StrCat("/callback?code=foo&state=", TEST_ENCODED_STATE)},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=",
                              TEST_STATE_CSRF_TOKEN)},
      {"cookie", absl::StrCat(default_cookie_names_.code_verifier_, ".", TEST_FLOW_ID, "=",
                              TEST_ENCRYPTED_CODE_VERIFIER)}};
  auto encoder_decoder = codec_client_->startRequest(headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  waitForOAuth2Response("token_secret");
  response->waitForHeaders();
  EXPECT_EQ("302", response->headers().getStatusValue());

  // Send back every cookie the browser stores, as name=value pairs.
  Http::TestRequestHeaderMapImpl replay{
      {":method", "GET"},
      {":path", absl::StrCat("/callback?code=foo&state=", TEST_ENCODED_STATE)},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"},
      {"cookie", absl::StrCat(default_cookie_names_.oauth_nonce_, ".", TEST_FLOW_ID, "=",
                              TEST_STATE_CSRF_TOKEN)}};
  const auto set_cookies = response->headers().get(Http::Headers::get().SetCookie);
  for (size_t i = 0; i < set_cookies.size(); ++i) {
    const absl::string_view set_cookie = set_cookies[i]->value().getStringView();
    EXPECT_LE(set_cookie.size(), DefaultMaxTokenCookieSize);
    const absl::string_view name_value = set_cookie.substr(0, set_cookie.find(';'));
    if (!absl::EndsWith(name_value, "=deleted")) {
      replay.addCopy(Http::Headers::get().Cookie, name_value);
    }
  }
  EXPECT_EQ("2",
            Http::Utility::parseSetCookieValue(
                response->headers(), absl::StrCat(default_cookie_names_.bearer_token_, "_chunks")));
  RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
  cleanup();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto replay_response = codec_client_->makeHeaderOnlyRequest(replay);
  replay_response->waitForHeaders();
  // A logged-in callback redirects to the original URL instead of starting a new token exchange.
  EXPECT_EQ("302", replay_response->headers().getStatusValue());
  EXPECT_EQ("http://traffic.example.com/not/_oauth", replay_response->headers().getLocationValue());
  RELEASE_ASSERT(replay_response->waitForEndStream(), "unexpected timeout");
  cleanup();
}

class OauthForwardAuthorizationQueryParametersIntegrationTest : public OauthIntegrationTest {
public:
  void setOauthConfig() override {
    OauthIntegrationTest::setOauthConfig();
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* filter = hcm.mutable_http_filters(0);
          envoy::extensions::filters::http::oauth2::v3::OAuth2 oauth2;
          ASSERT_TRUE(filter->typed_config().UnpackTo(&oauth2));
          oauth2.mutable_config()->set_authorization_endpoint(
              "https://oauth.com/oauth/authorize/?prompt=select_account");
          oauth2.mutable_config()->add_forward_authorization_query_parameters("login_hint");
          oauth2.mutable_config()->add_forward_authorization_query_parameters("prompt");
          std::ignore = filter->mutable_typed_config()->PackFrom(oauth2);
        });
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndGrpcTypes,
                         OauthForwardAuthorizationQueryParametersIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS_WITH_GCM_FLAG,
                         OauthIntegrationTest::oauthIntegrationParamsToString);

TEST_P(OauthForwardAuthorizationQueryParametersIntegrationTest,
       ForwardsAllowlistedQueryParamsToAuthorizationEndpoint) {
  on_server_init_function_ = [&]() {
    createLdsStream();
    sendLdsResponse({MessageUtil::getYamlStringFromMessage(listener_config_)}, "initial");
  };
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", "/login?login_hint=alice%2Btest%40example.com&prompt=login&unlisted=dropme"},
      {":scheme", "http"},
      {"x-forwarded-proto", "http"},
      {":authority", "authority"}};

  auto response = codec_client_->makeHeaderOnlyRequest(headers);
  response->waitForHeaders();
  EXPECT_EQ("302", response->headers().getStatusValue());

  const std::string location(response->headers().getLocationValue());
  const auto params = Http::Utility::QueryParamsMulti::parseQueryString(location);
  EXPECT_EQ(params.getFirstValue("login_hint"), "alice%2Btest%40example.com");
  EXPECT_EQ(params.getFirstValue("prompt"), "login");
  EXPECT_FALSE(params.getFirstValue("unlisted").has_value());
  EXPECT_EQ(params.getFirstValue("client_id"), "foo");
  EXPECT_EQ(params.getFirstValue("response_type"), "code");

  ASSERT_TRUE(params.getFirstValue("state").has_value());
  const std::string decoded_state = Base64Url::decode(params.getFirstValue("state").value());
  EXPECT_THAT(
      decoded_state,
      testing::HasSubstr(
          "\"url\":\"http://authority/login?login_hint=alice%2Btest%40example.com&prompt=login"
          "&unlisted=dropme\""));

  RELEASE_ASSERT(response->waitForEndStream(), "unexpected timeout");
  cleanup();
}

} // namespace
} // namespace Oauth2
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
